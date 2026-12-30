#pragma once
#include <array>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "davinci/payloads.hpp"

namespace dv {

struct CopyBlock;

// dv.load, an asynchronous system of DaVinci's own: it reads files, decodes pictures, reads models and has shaders compiled on threads of this process, only what it's asked for, so it needs no copy of the ECS.
class Loader {
public:
    // What a job hands in: `finish` runs in a step, and one step takes only so many `bytes`.
    struct Done {
        std::function<void(World&)> finish;
        size_t bytes = 0;
    };
    using Work = std::function<Done()>;
    // Runs a job's work; it has also failed when it throws, such as for want of memory.
    template <class F> static bool worked(F&& run, std::string& error) {
        try {
            return run();
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
    }

    explicit Loader(World& w);
    ~Loader();
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;

    // Adds dv.load to the world, whose next step starts its threads.
    static void install(World& w);
    // Takes it off, once its threads have ended.
    static void remove(World& w);

    // Reads a payload from this machine's files, for an entity or, without one, for code; Payloads::arrive takes it.
    void read(Hash128 h, Id entity);
    // Has `check` put together, on the readers' threads, a payload that another machine sent; what that hands in puts it.
    void check(Hash128 h, Work check);
    // Whether one of the two is still under way.
    bool reads(Hash128 h) const;
    // Runs `work` beside the steps. While `key` is under way, another entity that asks for it only adds its place.
    void compute(Hash128 key, Id entity, Work work);
    // The same for a shader, which waits for no picture.
    void compile(Hash128 key, Id entity, Work work);
    // The same for an outline, and for giving back the memory of a picture that was sent, which wait for neither.
    void encode(Hash128 key, Id entity, Work work);

    // Gives the threads what was asked for, with where its entities are now.
    void hand_over();
    // In dv.payloads: hands over, and takes what is done.
    void step();
    // Takes one payload that is read already now, ahead of its turn; it counts to what the next step() takes.
    bool take(Hash128 h);
    // Nothing is asked for that hasn't been handed in.
    bool idle() const;

private:
    class Pool;
    class Run;
    void stop();
    void finish(Done& done);
    std::array<Pool*, 4> pools() const { return {reading_.get(), computing_.get(), compiling_.get(), encoding_.get()}; }

    World& w_;
    // For what mostly waits, for what computes, for shaders, and for outlines and the memory of pictures that were sent, so none holds up another.
    std::unique_ptr<Pool> reading_, computing_, compiling_, encoding_;
    // dv.load's, while it runs.
    CopyBlock* block_ = nullptr;
};

} // namespace dv
