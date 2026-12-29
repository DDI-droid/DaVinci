#pragma once
#include <sys/types.h>

#include <chrono>
#include <list>
#include <map>
#include <memory>
#include <vector>

#include "cursor.hpp"
#include "hook.hpp"
#include "keyboard.hpp"
#include "pen.hpp"
#include "pointer.hpp"
#include "server.hpp"
#include "text_input.hpp"
#include "touch.hpp"
#include "xwayland.hpp"

namespace dv::compositor {

// How the app ended: its exit code, or the signal that killed it.
struct AppStatus {
    int code = 0;
    int signal = 0;
};

// Every inherited fd past stdio but the display channel, taken before anything else opens fds.
std::vector<int> take_app_channels();

// One app's headless compositor: one output the app fills, its frames out to the node, the node's input in.
class Compositor {
public:
    bool start(int width, int height);
    // The app gets stdio and its channels, at their numbers, and nothing else.
    bool spawn(char** app, bool outlives_app, const std::vector<int>& channels);
    void run() { wl_display_run(server_.display); }
    AppStatus status() const { return status_; }
    ~Compositor();

private:
    // One xdg toplevel, fullscreen at the output's size.
    struct View {
        Compositor* compositor = nullptr;
        wlr_xdg_toplevel* toplevel = nullptr;
        Hook commit, map, destroy;
        void on_commit();
        void on_map();
        void on_destroy() { compositor->forget(this); }
    };
    // A menu or tooltip, placed under its parent and kept on the output.
    struct Popup {
        Compositor* compositor = nullptr;
        wlr_xdg_popup* popup = nullptr;
        Hook commit, destroy;
        void on_commit();
        void on_destroy() { compositor->forget(this); }
    };
    // A frame from its commit until the node gives its buffer back; the node gets it once the GPU has drawn it.
    struct InFlight {
        Compositor* compositor = nullptr;
        wlr_buffer* buffer = nullptr;
        std::chrono::steady_clock::time_point since;
        process::display::Frame frame;
        std::vector<int> fds;
        wl_event_source* drawing = nullptr;
        void send();
        ~InFlight();
    };

    bool make_backend();
    bool make_globals();
    bool make_seat();
    bool start_input();
    bool watch_display_channel();
    bool watch_signals();
    void stop_input();
    void on_new_output(wlr_output* output);
    void on_frame();
    void on_output_commit(wlr_output_event_commit* event);
    void on_new_toplevel(wlr_xdg_toplevel* toplevel);
    void on_new_popup(wlr_xdg_popup* popup);
    void forget(View* view);
    void forget(Popup* popup);
    void on_children_exited();
    void end_if_only_xwayland_left();
    void on_display_readable();
    void dispatch(const char* packet, size_t size);
    void export_frame(const wlr_output_state& state);
    bool describe(wlr_buffer* buffer, process::display::Frame& f, std::vector<int>& fds);
    void release_frame(uint64_t sequence);
    void release_stale_frames();
    void resize(const process::display::Resize& m);
    void take_size(int width, int height);
    bool commit_mode(int width, int height);

    Server server_;
    wlr_backend* backend_ = nullptr;
    wlr_allocator* allocator_ = nullptr;
    wlr_compositor* compositor_ = nullptr;
    wlr_output_layout* layout_ = nullptr;
    wlr_scene_output_layout* scene_layout_ = nullptr;
    wlr_output* output_ = nullptr;
    int refresh_ = 60000; // in thousandths of a frame a second
    wlr_scene_output* scene_output_ = nullptr;
    wlr_xdg_shell* xdg_shell_ = nullptr;
    Keyboard keyboard_;
    TextInput text_input_;
    Pointer pointer_;
    Touch touch_;
    Pen pen_;
    Cursor cursor_;
    Xwayland xwayland_;
    wl_event_source* release_timer_ = nullptr;
    pid_t app_ = 0;
    bool outlives_app_ = false;
    AppStatus status_;
    uint64_t sequence_ = 0;
    std::map<uint64_t, InFlight> in_flight_;
    // A frame found no room; the output is drawn once more when there is some, so the node always gets the last one.
    bool left_out_ = false;
    std::list<std::unique_ptr<View>> views_;
    std::list<std::unique_ptr<Popup>> popups_;
    Hook new_output_, frame_, output_commit_, new_toplevel_, new_popup_;
};

} // namespace dv::compositor
