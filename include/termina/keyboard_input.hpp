#pragma once

#include <SDL.h>
#include <array>

namespace termina {

class KeyboardInput {
public:
    void beginFrame() {pressed_.fill(false);}
    void processEvent(const SDL_Event& event) {
        if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            keys_.fill(false);
            pressed_.fill(false);
            return;
        }
        if (event.type != SDL_KEYDOWN && event.type != SDL_KEYUP) return;
        const SDL_Scancode scancode = event.key.keysym.scancode;
        if (scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_NUM_SCANCODES) return;
        const auto index=static_cast<std::size_t>(scancode);
        if(event.type==SDL_KEYDOWN && !event.key.repeat && !keys_[index])pressed_[index]=true;
        keys_[index] = event.type == SDL_KEYDOWN;
    }

    bool down(SDL_Scancode scancode) const {
        return scancode > SDL_SCANCODE_UNKNOWN &&
            scancode < SDL_NUM_SCANCODES &&
            keys_[static_cast<std::size_t>(scancode)];
    }

    bool pressedThisFrame(SDL_Scancode scancode) const {
        return scancode>SDL_SCANCODE_UNKNOWN && scancode<SDL_NUM_SCANCODES && pressed_[static_cast<std::size_t>(scancode)];
    }

    int moveX() const {
        if (down(SDL_SCANCODE_LEFT) || down(SDL_SCANCODE_A)) return -1;
        if (down(SDL_SCANCODE_RIGHT) || down(SDL_SCANCODE_D)) return 1;
        return 0;
    }

    int moveY() const {
        if (down(SDL_SCANCODE_UP) || down(SDL_SCANCODE_W)) return -1;
        if (down(SDL_SCANCODE_DOWN) || down(SDL_SCANCODE_S)) return 1;
        return 0;
    }

    // Mirrors MV Input._updateDirection's preferred-axis handling.
    void applyPreferredAxis(int& x, int& y) {
        if (x != 0 && y != 0) {
            if (preferredAxis_ == PreferredAxis::Horizontal) y = 0;
            else x = 0;
        } else if (x != 0) {
            preferredAxis_ = PreferredAxis::Vertical;
        } else if (y != 0) {
            preferredAxis_ = PreferredAxis::Horizontal;
        }
    }

    bool shiftDown() const {
        return down(SDL_SCANCODE_LSHIFT) || down(SDL_SCANCODE_RSHIFT);
    }

private:
    enum class PreferredAxis { None, Horizontal, Vertical };
    std::array<bool, SDL_NUM_SCANCODES> keys_{};
    std::array<bool, SDL_NUM_SCANCODES> pressed_{};
    PreferredAxis preferredAxis_ = PreferredAxis::None;
};

class ControllerInput {
public:
    void beginFrame() {
        pressed_.fill(false);
    }

    void processEvent(const SDL_Event& event) {
        if (event.type == SDL_WINDOWEVENT &&
            event.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            reset();
            return;
        }
        if (event.type != SDL_CONTROLLERBUTTONDOWN &&
            event.type != SDL_CONTROLLERBUTTONUP) return;

        const int button = event.cbutton.button;
        if (button < 0 || button >= SDL_CONTROLLER_BUTTON_MAX) return;
        const std::size_t index = static_cast<std::size_t>(button);
        const bool isDown = event.type == SDL_CONTROLLERBUTTONDOWN;
        if (isDown && !buttons_[index]) pressed_[index] = true;
        buttons_[index] = isDown;
    }

    void reset() {
        buttons_.fill(false);
        pressed_.fill(false);
    }

    bool down(SDL_GameControllerButton button) const {
        const int index = static_cast<int>(button);
        return index >= 0 && index < SDL_CONTROLLER_BUTTON_MAX &&
            buttons_[static_cast<std::size_t>(index)];
    }

    bool pressedThisFrame(SDL_GameControllerButton button) const {
        const int index = static_cast<int>(button);
        return index >= 0 && index < SDL_CONTROLLER_BUTTON_MAX &&
            pressed_[static_cast<std::size_t>(index)];
    }

    bool confirmPressedThisFrame() const {
        return pressedThisFrame(SDL_CONTROLLER_BUTTON_A);
    }

    bool cancelDown() const {
        return down(SDL_CONTROLLER_BUTTON_B);
    }

    bool cancelPressedThisFrame() const {
        return pressedThisFrame(SDL_CONTROLLER_BUTTON_B);
    }

    bool pausePressedThisFrame() const {
        return pressedThisFrame(SDL_CONTROLLER_BUTTON_START);
    }

    bool debugMenuPressedThisFrame() const {
        return pressedThisFrame(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    }
    bool filePageUpPressedThisFrame() const {
        return pressedThisFrame(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    }

    int moveX() const {
        if (down(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) return -1;
        if (down(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) return 1;
        return 0;
    }

    int moveY() const {
        if (down(SDL_CONTROLLER_BUTTON_DPAD_UP)) return -1;
        if (down(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) return 1;
        return 0;
    }

    bool sprintDown() const {
        return down(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    }

private:
    std::array<bool, SDL_CONTROLLER_BUTTON_MAX> buttons_{};
    std::array<bool, SDL_CONTROLLER_BUTTON_MAX> pressed_{};
};

} // namespace termina
