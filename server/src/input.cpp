#include "input.hpp"
#include "util.hpp"

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <cmath>
#include <cstring>
#include <vector>

#include "virtual-keyboard-unstable-v1.h"
#include "wlr-virtual-pointer-unstable-v1.h"

namespace glass {

struct Input::Outputs {
    struct Entry {
        wl_output *wl;
        std::string name;
    };
    std::vector<Entry> list;
};

namespace {

void outGeometry(void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *, const char *, int32_t) {}
void outMode(void *, wl_output *, uint32_t, int32_t, int32_t, int32_t) {}
void outDone(void *, wl_output *) {}
void outScale(void *, wl_output *, int32_t) {}
void outName(void *d, wl_output *, const char *n) { *static_cast<std::string *>(d) = n; }
void outDesc(void *, wl_output *, const char *) {}
const wl_output_listener outputListener{outGeometry, outMode, outDone, outScale, outName, outDesc};

struct Binder {
    Input *self;
    wl_seat **seat;
    zwlr_virtual_pointer_manager_v1 **pointerMgr;
    zwp_virtual_keyboard_manager_v1 **keyboardMgr;
    Input::Outputs *outputs;
};

void regGlobal(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    auto *b = static_cast<Binder *>(d);
    std::string_view i = iface;
    if (i == wl_seat_interface.name && !*b->seat) {
        *b->seat = static_cast<wl_seat *>(wl_registry_bind(r, name, &wl_seat_interface, 1));
    } else if (i == zwlr_virtual_pointer_manager_v1_interface.name) {
        *b->pointerMgr = static_cast<zwlr_virtual_pointer_manager_v1 *>(
            wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, std::min(ver, 2u)));
    } else if (i == zwp_virtual_keyboard_manager_v1_interface.name) {
        *b->keyboardMgr = static_cast<zwp_virtual_keyboard_manager_v1 *>(
            wl_registry_bind(r, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
    } else if (i == wl_output_interface.name && ver >= 4) {
        auto &e = b->outputs->list.emplace_back();
        e.wl = static_cast<wl_output *>(wl_registry_bind(r, name, &wl_output_interface, 4));
    }
}
void regRemove(void *, wl_registry *, uint32_t) {}
const wl_registry_listener registryListener{regGlobal, regRemove};

constexpr uint32_t kExtent = 1u << 20;

} // namespace

Input::~Input() { stop(); }

bool Input::start(const std::string &output) {
    stop();
    std::lock_guard lk(mu_);
    display_ = wl_display_connect(nullptr);
    if (!display_) return false;
    outputs_ = new Outputs;
    registry_ = wl_display_get_registry(display_);
    Binder b{this, &seat_, &pointerMgr_, &keyboardMgr_, outputs_};
    wl_registry_add_listener(registry_, &registryListener, &b);
    wl_display_roundtrip(display_);
    for (auto &o : outputs_->list) wl_output_add_listener(o.wl, &outputListener, &o.name);
    wl_display_roundtrip(display_);
    if (!seat_ || !pointerMgr_ || !keyboardMgr_) {
        log("input", "compositor lacks virtual pointer/keyboard support");
        return false;
    }

    wl_output *target = outputs_->list.empty() ? nullptr : outputs_->list.front().wl;
    for (auto &o : outputs_->list)
        if (o.name == output) target = o.wl;
    pointer_ = target && zwlr_virtual_pointer_manager_v1_get_version(pointerMgr_) >= 2
                   ? zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(pointerMgr_, seat_, target)
                   : zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pointerMgr_, seat_);

    // The default keymap (XKB_DEFAULT_* or us); the page sends physical key positions.
    xkb_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    keymap_ = xkb_keymap_new_from_names(xkb_, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    state_ = xkb_state_new(keymap_);
    char *text = xkb_keymap_get_as_string(keymap_, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = std::strlen(text) + 1;
    int fd = memfd_create("glass-keymap", MFD_CLOEXEC);
    if (fd < 0 || write(fd, text, size) != ssize_t(size)) {
        free(text);
        return false;
    }
    free(text);
    keyboard_ = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(keyboardMgr_, seat_);
    zwp_virtual_keyboard_v1_keymap(keyboard_, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    close(fd);
    wl_display_flush(display_);

    running_ = true;
    thread_ = std::thread([this] { run(); });
    return true;
}

void Input::stop() {
    releaseAll();
    running_ = false;
    if (thread_.joinable()) thread_.join();
    std::lock_guard lk(mu_);
    if (pointer_) zwlr_virtual_pointer_v1_destroy(pointer_);
    if (keyboard_) zwp_virtual_keyboard_v1_destroy(keyboard_);
    if (pointerMgr_) zwlr_virtual_pointer_manager_v1_destroy(pointerMgr_);
    if (keyboardMgr_) zwp_virtual_keyboard_manager_v1_destroy(keyboardMgr_);
    if (outputs_) {
        for (auto &o : outputs_->list) wl_output_destroy(o.wl);
        delete outputs_;
    }
    if (seat_) wl_seat_destroy(seat_);
    if (registry_) wl_registry_destroy(registry_);
    if (display_) wl_display_disconnect(display_);
    if (state_) xkb_state_unref(state_);
    if (keymap_) xkb_keymap_unref(keymap_);
    if (xkb_) xkb_context_unref(xkb_);
    pointer_ = nullptr;
    keyboard_ = nullptr;
    pointerMgr_ = nullptr;
    keyboardMgr_ = nullptr;
    outputs_ = nullptr;
    seat_ = nullptr;
    registry_ = nullptr;
    display_ = nullptr;
    state_ = nullptr;
    keymap_ = nullptr;
    xkb_ = nullptr;
}

void Input::run() {
    // Only drains events (pings, output changes); requests are flushed by the callers.
    int fd = wl_display_get_fd(display_);
    while (running_) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 100) > 0) {
            std::lock_guard lk(mu_);
            if (wl_display_dispatch(display_) < 0) break;
        }
    }
}

uint32_t Input::ms() { return uint32_t(monoUs() / 1000); }

void Input::frame() {
    zwlr_virtual_pointer_v1_frame(pointer_);
    wl_display_flush(display_);
}

void Input::moveTo(double x, double y) {
    std::lock_guard lk(mu_);
    if (!pointer_) return;
    x = std::clamp(x, 0.0, 1.0);
    y = std::clamp(y, 0.0, 1.0);
    zwlr_virtual_pointer_v1_motion_absolute(pointer_, ms(), uint32_t(x * (kExtent - 1)), uint32_t(y * (kExtent - 1)), kExtent, kExtent);
    frame();
}

void Input::moveBy(double dx, double dy) {
    std::lock_guard lk(mu_);
    if (!pointer_) return;
    zwlr_virtual_pointer_v1_motion(pointer_, ms(), wl_fixed_from_double(dx), wl_fixed_from_double(dy));
    frame();
}

void Input::button(int button, bool down) {
    std::lock_guard lk(mu_);
    if (!pointer_) return;
    if (down ? !buttonsDown_.insert(button).second : !buttonsDown_.erase(button)) return;
    zwlr_virtual_pointer_v1_button(pointer_, ms(), button, down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    frame();
}

void Input::wheel(double dx, double dy) {
    std::lock_guard lk(mu_);
    if (!pointer_) return;
    zwlr_virtual_pointer_v1_axis_source(pointer_, WL_POINTER_AXIS_SOURCE_WHEEL);
    for (auto [axis, v] : {std::pair{WL_POINTER_AXIS_VERTICAL_SCROLL, dy}, std::pair{WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx}}) {
        int steps = int(std::lround(v));
        if (steps) zwlr_virtual_pointer_v1_axis_discrete(pointer_, ms(), axis, wl_fixed_from_double(15.0 * steps), steps);
    }
    frame();
}

void Input::scroll(double dx, double dy) {
    std::lock_guard lk(mu_);
    if (!pointer_) return;
    zwlr_virtual_pointer_v1_axis_source(pointer_, WL_POINTER_AXIS_SOURCE_FINGER);
    if (dy) zwlr_virtual_pointer_v1_axis(pointer_, ms(), WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(dy));
    if (dx) zwlr_virtual_pointer_v1_axis(pointer_, ms(), WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(dx));
    frame();
}

void Input::key(uint32_t code, bool down) {
    std::lock_guard lk(mu_);
    if (!keyboard_) return;
    if (down ? !keysDown_.insert(code).second : !keysDown_.erase(code)) return;
    zwp_virtual_keyboard_v1_key(keyboard_, ms(), code, down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    // wlroots leaves modifier state to virtual keyboards, so track it here.
    auto changed = xkb_state_update_key(state_, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (changed) {
        zwp_virtual_keyboard_v1_modifiers(keyboard_, xkb_state_serialize_mods(state_, XKB_STATE_MODS_DEPRESSED),
                                          xkb_state_serialize_mods(state_, XKB_STATE_MODS_LATCHED),
                                          xkb_state_serialize_mods(state_, XKB_STATE_MODS_LOCKED),
                                          xkb_state_serialize_layout(state_, XKB_STATE_LAYOUT_EFFECTIVE));
    }
    wl_display_flush(display_);
}

void Input::releaseAll() {
    std::set<uint32_t> keys, buttons;
    {
        std::lock_guard lk(mu_);
        keys = keysDown_;
        buttons = buttonsDown_;
    }
    for (auto k : keys) key(k, false);
    for (auto b : buttons) button(b, false);
}

} // namespace glass
