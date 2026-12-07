#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <thread>

struct wl_display;
struct wl_registry;
struct wl_seat;
struct wl_output;
struct zwlr_virtual_pointer_manager_v1;
struct zwlr_virtual_pointer_v1;
struct zwp_virtual_keyboard_manager_v1;
struct zwp_virtual_keyboard_v1;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace glass {

// Injects pointer and keyboard events through the compositor's virtual input protocols.
class Input {
public:
    ~Input();
    bool start(const std::string &output);
    void stop();

    void moveTo(double x, double y); // 0..1 across the captured output
    void moveBy(double dx, double dy);
    void button(int button, bool down); // Linux BTN_* code
    void wheel(double dx, double dy);   // notches
    void scroll(double dx, double dy);  // pixels, smooth
    void key(uint32_t code, bool down); // Linux KEY_* code
    void releaseAll();

    struct Outputs;

private:
    void run();
    void frame();
    uint32_t ms();

    std::mutex mu_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    wl_display *display_ = nullptr;
    wl_registry *registry_ = nullptr;
    wl_seat *seat_ = nullptr;
    zwlr_virtual_pointer_manager_v1 *pointerMgr_ = nullptr;
    zwlr_virtual_pointer_v1 *pointer_ = nullptr;
    zwp_virtual_keyboard_manager_v1 *keyboardMgr_ = nullptr;
    zwp_virtual_keyboard_v1 *keyboard_ = nullptr;
    xkb_context *xkb_ = nullptr;
    xkb_keymap *keymap_ = nullptr;
    xkb_state *state_ = nullptr;
    std::set<uint32_t> keysDown_, buttonsDown_;
    Outputs *outputs_ = nullptr;
};

} // namespace glass
