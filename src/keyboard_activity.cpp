#include "keyboard_activity.hpp"
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <array>
#include <bit>
#include <utility>
#include <cstddef>

struct KeyboardActivity::Impl {
    Display *display = nullptr;
    Window root = 0;
    KeyCode shortcut = 0;
    std::array<char, 32> previous{};
    std::array<unsigned char, 32> ignored{};
    bool tracking = true;
    std::function<void()> calibration;
    qint64 lastKeyTime = -1000000;
    quint64 pressCount = 0;

    explicit Impl(std::function<void()> onCalibrate) : calibration(std::move(onCalibrate)) {
        display = XOpenDisplay(nullptr);
        if (!display) return;
        root = DefaultRootWindow(display);
        shortcut = XKeysymToKeycode(display, XK_c);

        for (KeySym sym : {XK_Shift_L, XK_Shift_R, XK_Control_L, XK_Control_R,
                           XK_Alt_L, XK_Alt_R, XK_Super_L, XK_Super_R,
                           XK_Meta_L, XK_Meta_R, XK_Caps_Lock}) {
            const KeyCode key = XKeysymToKeycode(display, sym);
            if (key) ignored[key / 8] |= static_cast<unsigned char>(1u << (key % 8));
        }

        if (shortcut) {
            for (unsigned int mods : {0u, unsigned(LockMask),
                                      unsigned(Mod2Mask), unsigned(LockMask | Mod2Mask)}) {
                XGrabKey(display, shortcut, Mod4Mask | ShiftMask | mods,
                         root, True, GrabModeAsync, GrabModeAsync);
            }
            XFlush(display);
        }
        XQueryKeymap(display, previous.data());
    }

    ~Impl() {
        if (!display) return;
        if (shortcut) {
            for (unsigned int mods : {0u, unsigned(LockMask),
                                      unsigned(Mod2Mask), unsigned(LockMask | Mod2Mask)}) {
                XUngrabKey(display, shortcut, Mod4Mask | ShiftMask | mods, root);
            }
        }
        XCloseDisplay(display);
    }

    void poll(qint64 now, bool enabled) {
        if (!display) return;
        while (XPending(display) > 0) {
            XEvent e{};
            XNextEvent(display, &e);
            if (e.type == KeyPress && e.xkey.keycode == shortcut &&
                (e.xkey.state & (Mod4Mask | ShiftMask)) == (Mod4Mask | ShiftMask)) {
                calibration();
            }
        }

        // Keep the grabbed calibration shortcut working with typing disabled,
        // but avoid synchronous keymap requests until the switch is back on.
        if (!enabled) {
            tracking = false;
            lastKeyTime = -1000000;
            return;
        }
        std::array<char, 32> current{};
        XQueryKeymap(display, current.data());
        if (!tracking) {
            previous = current;  // A held key is not a new press on re-enable.
            tracking = true;
            return;
        }
        if (current == previous) return;
        unsigned presses = 0;
        for (std::size_t byte = 1; byte < current.size(); ++byte) {
            const unsigned rising = static_cast<unsigned char>(current[byte]) &
                                    ~static_cast<unsigned char>(previous[byte]) &
                                    ~ignored[byte];
            presses += std::popcount(rising);
        }
        if (presses) {
            lastKeyTime = now;
            pressCount += presses;
        }
        previous = current;
    }
};

KeyboardActivity::KeyboardActivity(std::function<void()> callback)
    : impl_(std::make_unique<Impl>(std::move(callback))) {}

KeyboardActivity::~KeyboardActivity() = default;

void KeyboardActivity::poll(qint64 now, bool enabled) { impl_->poll(now, enabled); }

bool KeyboardActivity::recentlyTyping(qint64 now) const {
    return impl_->display && (now - impl_->lastKeyTime < 950);
}

quint64 KeyboardActivity::pressCount() const { return impl_->pressCount; }
