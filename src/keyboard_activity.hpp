#pragma once
#include <functional>
#include <memory>

// X11 activity only. The animation receives a count, never keys or text.
// The calibration shortcut remains available with the reaction disabled.
class KeyboardActivity {
public:
    KeyboardActivity(std::function<void()> calibrate,
                     std::function<void(unsigned)> presses);
    ~KeyboardActivity();
    KeyboardActivity(const KeyboardActivity &) = delete;
    KeyboardActivity &operator=(const KeyboardActivity &) = delete;

    void setEnabled(bool enabled);
    [[nodiscard]] bool usesXInput2() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
