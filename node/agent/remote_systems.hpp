#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "agent/host.hpp"
#include "agent/observer_turns.hpp"
#include "agent/system_turns.hpp"
#include "agent/target_metadata.hpp"
#include "agent/telling.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"

namespace dv::code_process {

// A joined board runs the code in its list in its own code process.
class RemoteSystems {
public:
    RemoteSystems(SharedWorld& shared, World& world, HostSettings settings)
        : w_(world), host_(shared, without_agent(std::move(settings))), telling_(world, host_), systems_(world, host_, telling_), observers_(world, host_, telling_, true) {
        library_system(w_, "dv.code_process.observers", [this](World&) { observers_.round(); });
        host_.on_loaded = [this](const LoadResult& loaded) {
            if (!host_.retiring()) { systems_.loaded(loaded.registered); observers_.loaded(loaded.registered); }
        };
        host_.on_wrong_build = [this](const std::string& why) {
            for (const auto& each : ended_) {
                const uint64_t behavior = systems_.behavior(each.first) ? systems_.behavior(each.first) : observers_.behavior(each.first);
                if (!behavior || !host_.ready_for_system(behavior)) each.second(why);
            }
        };
        telling_.on_say = [this](const std::string& who, const std::string& text) {
            const size_t start = who.starts_with("system ") ? 7 : who.starts_with("observer ") ? 9 : 0;
            if (start && ended_.contains(who.substr(start))) reasons_[who.substr(start)] = text;
        };
        host_.on_asked = [this](const Registered& asked, uint16_t agent) { systems_.add(asked.systems, agent); observers_.add(asked.observers, agent); };
        host_.start();
    }
    ~RemoteSystems() { w_.remove_system("dv.code_process.observers"); }
    std::string add(Id machine, const std::string& name, const ipad_code::Place& place, Author author, std::function<void(const std::string&)> ended) {
        machine_ = machine;
        const auto list = tree_systems::list(w_, machine);
        if (!list) return "the machine's system list is not here";
        SessionState session;
        const tree_systems::Listed* wanted = nullptr;
        for (const auto& s : *list) {
            if (!s.code || !s.runs() || s.native.empty()) continue;
            Reader metadata(s.native);
            const std::string build = metadata.str();
            if (build.empty() || (!session.build.empty() && session.build != build)) return "its code is for another version of DaVinci";
            session.build = build;
            bool ready = true;
            for (Hash128 hash : s.libraries) {
                const auto [bytes, size] = metadata.bytes();
                compiler::Code code;
                const PayloadBytes* library = w_.payloads().fetch(hash, w_.step_number());
                if (!library || !compiler::decode({bytes, size}, code)) { ready = false; break; }
                code.library.assign(library->data(), library->data() + library->size());
                if (std::none_of(session.snippets.begin(), session.snippets.end(), [&](const KeptSnippet& k) { return k.id == code.id; })) {
                    session.snippets.push_back(KeptSnippet{.source = code.source, .code = compiler::encode(code), .id = code.id, .needs = code.needs});
                }
            }
            TargetMetadata target;
            size_t prefix = 0;
            if (ready && !metadata.failed() && (metadata.done() || target_metadata(s, target, prefix)) && s.name == name) wanted = &s;
        }
        if (!wanted || !wanted->behavior) return "its native code cannot be read";
        host_.set_session(std::move(session));
        host_.retire();
        if (wanted->phase == World::Phase::Observers) {
            Reader observer(wanted->observer);
            ObserverEntry entry{.name = name, .behavior = wanted->behavior, .type = compiler::get_desc(observer),
                                .hears = World::Hears(observer.u8()), .entity = observer.id(), .existing = Existing(observer.u8())};
            if (observer.failed() || !observer.done()) return "its observer cannot be read";
            observers_.add({entry}, author.agent);
        } else {
            SystemEntry entry{.name = name, .behavior = wanted->behavior, .how_often = wanted->how_often, .asynchronous = wanted->asynchronous};
            entry.place = {World::Phase::Systems, place.before.empty() ? place.after : place.before, !place.before.empty()};
            systems_.add({entry}, author.agent);
        }
        ended_[name] = std::move(ended);
        if (wanted->asynchronous || wanted->how_often.once) asynchronous_[name] = {wanted->code, wanted->since};
        else asynchronous_.erase(name);
        return {};
    }

    void poll() {
        host_.wake();
        host_.poll();
        shown_.show(w_, host_, observers_.names(), !systems_.empty() || !observers_.empty(), 0);
        telling_.tell();
        if (auto list = machine_ && w_.alive(machine_) ? tree_systems::list(w_, machine_) : std::nullopt)
            for (const auto& s : *list)
                if (s.code && s.runs() && s.how_often.once && ended_.contains(s.name)) asynchronous_[s.name] = {s.code, s.since};
        std::erase_if(asynchronous_, [&](const auto& each) {
            if (w_.has_system(each.first)) return false;
            auto list = tree_systems::list(w_, machine_);
            if (!list) return false;
            const auto found = std::find_if(list->begin(), list->end(), [&](const auto& s) {
                return s.name == each.first && s.code == each.second.first && s.since == each.second.second && s.runs();
            });
            if (found != list->end()) {
                list->erase(found);
                tree_systems::set_list(w_, machine_, *list);
            }
            ended_.erase(each.first);
            return true;
        });
        bool wrote_reasons = false;
        if (!reasons_.empty()) {
            if (auto list = tree_systems::list(w_, machine_)) {
                for (auto& s : *list)
                    if (const auto reason = reasons_.find(s.name); reason != reasons_.end()) {
                        s.why = reason->second;
                        if (s.phase == World::Phase::Observers && s.why == "its code no longer loads, so it is gone") s.crashed = true;
                    }
                tree_systems::set_list(w_, machine_, *list);
                wrote_reasons = true;
            }
        }
        std::erase_if(ended_, [&](const auto& each) {
            const uint64_t behavior = observers_.behavior(each.first);
            if (!behavior || !host_.disabled(behavior)) return false;
            each.second("its code crashed or ran past its deadline");
            return true;
        });
        for (const auto& s : w_.systems()) {
            const auto found = ended_.find(s.name);
            if (found == ended_.end() || !s.crashed) continue;
            const auto reason = reasons_.find(s.name);
            if (reason != reasons_.end()) found->second(reason->second);
            else {
                const auto notices = host_.look(s.author.agent).notices;
                found->second(notices.empty() ? "its code process ended" : notices.back());
            }
            ended_.erase(found);
        }
        if (wrote_reasons) reasons_.clear();
    }

private:
    static HostSettings without_agent(HostSettings settings) { settings.with_agent = false; return settings; }
    World& w_;
    Host host_;
    Telling telling_;
    SystemTurns systems_;
    ObserverTurns observers_;
    ShownSystems shown_;
    std::map<std::string, std::function<void(const std::string&)>> ended_;
    std::map<std::string, std::string> reasons_;
    std::map<std::string, std::pair<Hash128, uint64_t>> asynchronous_;
    Id machine_;
};

} // namespace dv::code_process
