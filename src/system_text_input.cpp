#include "termina/system_text_input.hpp"
#include "termina/text_input.hpp"

#if TERMINA_VITA
#include <psp2/ime_dialog.h>
#include <psp2/sysmodule.h>
#endif

#include <algorithm>

namespace termina {

SystemTextInput::~SystemTextInput() { close(); }

bool SystemTextInput::begin(const std::string& initialText, int maxLength) {
    close();
    error_ = 0;
#if TERMINA_VITA
    if (sceSysmoduleIsLoaded(SCE_SYSMODULE_IME) < 0) {
        error_ = sceSysmoduleLoadModule(SCE_SYSMODULE_IME);
        if (error_ < 0) return false;
    }
    initial_ = inputUtf16(initialText, std::clamp(maxLength, 1, 2048));
    buffer_.fill(0);
    std::copy(initial_.begin(), initial_.end(), buffer_.begin());
    static const SceWChar16 title[] = {'E','n','t','e','r',' ','a',' ','n','a','m','e',0};
    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    param.type = SCE_IME_TYPE_DEFAULT;
    param.dialogMode = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    param.textBoxMode = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    param.title = title;
    param.maxTextLength = std::clamp(maxLength, 1, 2048);
    param.initialText = initial_.data();
    param.inputTextBuffer = buffer_.data();
    error_ = sceImeDialogInit(&param);
    active_ = error_ >= 0;
#else
    (void)initialText;
    (void)maxLength;
#endif
    return active_;
}

SystemTextInput::Result SystemTextInput::poll(std::string& text) {
#if TERMINA_VITA
    if (active_ && sceImeDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult result{};
        error_ = sceImeDialogGetResult(&result);
        const bool accepted = error_ >= 0 && result.result >= 0 &&
            result.button == SCE_IME_DIALOG_BUTTON_ENTER;
        if (accepted) text = inputUtf8(buffer_.data(), buffer_.size());
        sceImeDialogTerm();
        active_ = false;
        return accepted ? Result::Accepted : Result::Cancelled;
    }
#else
    (void)text;
#endif
    return Result::Pending;
}

void SystemTextInput::close() {
#if TERMINA_VITA
    if (active_) {
        if (sceImeDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING)
            sceImeDialogAbort();
        sceImeDialogTerm();
    }
#endif
    active_ = false;
}

} // namespace termina
