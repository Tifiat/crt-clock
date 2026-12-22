#include "keyboard_activity.hpp"
#include <QSocketNotifier>
#include <QTimer>
#include <array>
#include <bit>
#include <utility>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/extensions/XInput2.h>

struct KeyboardActivity::Impl {
    Display *display = XOpenDisplay(nullptr);
    Window root = 0;
    KeyCode shortcut = 0;
    int opcode = -1;
    bool enabled = false;
    bool xi2 = false;
    std::array<unsigned char, 32> ignored{};
    std::function<void()> calibrate;
    std::function<void(unsigned)> presses;
    std::unique_ptr<QSocketNotifier> notifier;
    QTimer fallback;
    std::array<char, 32> previous{};

    Impl(std::function<void()> onCalibrate, std::function<void(unsigned)> onPress)
        : calibrate(std::move(onCalibrate)), presses(std::move(onPress)) {
        if (!display) return;
        root = DefaultRootWindow(display);
        for (KeySym sym : {XK_Shift_L, XK_Shift_R, XK_Control_L, XK_Control_R,
                           XK_Alt_L, XK_Alt_R, XK_Super_L, XK_Super_R,
                           XK_Meta_L, XK_Meta_R, XK_Caps_Lock}) {
            const KeyCode key = XKeysymToKeycode(display, sym);
            if (key) ignored[key / 8] |= static_cast<unsigned char>(1u << (key % 8));
        }

        shortcut = XKeysymToKeycode(display, XK_c);
        if (shortcut) {
            for (unsigned int mods : {0u, unsigned(LockMask),
                                      unsigned(Mod2Mask), unsigned(LockMask | Mod2Mask)}) {
                XGrabKey(display, shortcut, Mod4Mask | ShiftMask | mods,
                         root, True, GrabModeAsync, GrabModeAsync);
            }
        }

        int eventBase, errorBase, major = 2, minor = 0;
        xi2 = XQueryExtension(display, "XInputExtension", &opcode, &eventBase, &errorBase)
               && XIQueryVersion(display, &major, &minor) == Success && major >= 2;
        notifier = std::make_unique<QSocketNotifier>(ConnectionNumber(display),
                                                     QSocketNotifier::Read);
        QObject::connect(notifier.get(), &QSocketNotifier::activated, [this] { drain(); });
        QObject::connect(&fallback, &QTimer::timeout, [this] { pollLegacy(); });
        drain();
    }

    ~Impl() {
        fallback.stop();
        notifier.reset();
        if (display) XCloseDisplay(display); // Also releases this client's passive grabs.
    }

    void setEnabled(bool on) {
        if (!display || enabled == on) return;
        enabled = on;
        if (xi2) {
            // Subscribe once per master, without duplicate slave events.
            // An empty mask removes the subscription on opt-out.
            unsigned char bits[XIMaskLen(XI_RawKeyPress)]{};
            if (on) XISetMask(bits, XI_RawKeyPress);
            XIEventMask mask{XIAllMasterDevices, int(sizeof bits), bits};
            XISelectEvents(display, root, &mask, 1);
            XFlush(display);
        } else if (on) {
            // Compatibility only for X servers without XI2.
            XQueryKeymap(display, previous.data());
            fallback.start(40);
        } else {
            fallback.stop();
            previous.fill(0);
        }
        drain();
    }

    void drain() {
        unsigned count = 0;
        while (XPending(display)) {
            XEvent event{};
            XNextEvent(display, &event);
            if (event.type == KeyPress && event.xkey.keycode == shortcut &&
                (event.xkey.state & (Mod4Mask | ShiftMask)) == (Mod4Mask | ShiftMask)) {
                calibrate();
                continue;
            }
            auto &cookie = event.xcookie;
            if (event.type != GenericEvent || cookie.extension != opcode ||
                cookie.evtype != XI_RawKeyPress || !XGetEventData(display, &cookie))
                continue;
            const auto *raw = static_cast<const XIRawEvent *>(cookie.data);
            if (enabled && !(raw->flags & XIKeyRepeat) && raw->detail >= 8 &&
                raw->detail < 256 && !(ignored[raw->detail / 8] & (1u << (raw->detail % 8))))
                ++count;
            XFreeEventData(display, &cookie);
        }
        if (count) presses(count);
    }

    void pollLegacy() {
        std::array<char, 32> current{};
        XQueryKeymap(display, current.data());
        drain(); // The synchronous reply can queue a shortcut inside Xlib.
        if (current == previous) return;
        unsigned count = 0;
        for (std::size_t byte = 1; byte < current.size(); ++byte) {
            const unsigned rising = static_cast<unsigned char>(current[byte]) &
                                    ~static_cast<unsigned char>(previous[byte]) &
                                    ~ignored[byte];
            count += std::popcount(rising);
        }
        previous = current;
        if (count) presses(count);
    }
};

KeyboardActivity::KeyboardActivity(std::function<void()> calibrate,
                                   std::function<void(unsigned)> presses)
    : impl_(std::make_unique<Impl>(std::move(calibrate), std::move(presses))) {}

KeyboardActivity::~KeyboardActivity() = default;
void KeyboardActivity::setEnabled(bool enabled) { impl_->setEnabled(enabled); }
bool KeyboardActivity::usesXInput2() const { return impl_->xi2; }
