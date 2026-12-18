#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace termina {

// Owns the IME buffers until the native dialog has terminated. SDL's GXM
// renderer presents common dialogs, but SDL must not start its own blank IME.
class SystemTextInput {
public:
    enum class Result { Pending, Accepted, Cancelled };
    ~SystemTextInput();
    bool begin(const std::string& initialText, int maxLength);
    Result poll(std::string& text);
    bool active() const { return active_; }
    void close();
    int error() const { return error_; }

private:
    bool active_ = false;
    int error_ = 0;
    std::vector<std::uint16_t> initial_;
    std::array<std::uint16_t, 2049> buffer_{};
};

} // namespace termina
