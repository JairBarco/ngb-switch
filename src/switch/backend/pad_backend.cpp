// SPDX-License-Identifier: GPL-3.0-or-later
#include "pad_backend.hpp"

namespace ngb::sw {

// The platform SwBtn bits are defined to equal libnx's HidNpadButton bits; fail the build if libnx ever changes.
#define NGB_BTN_CHECK(sw, nx) static_assert(static_cast<uint64_t>(platform::sw) == static_cast<uint64_t>(nx), #sw " != " #nx)
NGB_BTN_CHECK(SW_A, HidNpadButton_A);
NGB_BTN_CHECK(SW_B, HidNpadButton_B);
NGB_BTN_CHECK(SW_X, HidNpadButton_X);
NGB_BTN_CHECK(SW_Y, HidNpadButton_Y);
NGB_BTN_CHECK(SW_STICK_L, HidNpadButton_StickL);
NGB_BTN_CHECK(SW_STICK_R, HidNpadButton_StickR);
NGB_BTN_CHECK(SW_L, HidNpadButton_L);
NGB_BTN_CHECK(SW_R, HidNpadButton_R);
NGB_BTN_CHECK(SW_ZL, HidNpadButton_ZL);
NGB_BTN_CHECK(SW_ZR, HidNpadButton_ZR);
NGB_BTN_CHECK(SW_PLUS, HidNpadButton_Plus);
NGB_BTN_CHECK(SW_MINUS, HidNpadButton_Minus);
NGB_BTN_CHECK(SW_LEFT, HidNpadButton_Left);
NGB_BTN_CHECK(SW_UP, HidNpadButton_Up);
NGB_BTN_CHECK(SW_RIGHT, HidNpadButton_Right);
NGB_BTN_CHECK(SW_DOWN, HidNpadButton_Down);
NGB_BTN_CHECK(SW_LEFT_SL, HidNpadButton_LeftSL);
NGB_BTN_CHECK(SW_LEFT_SR, HidNpadButton_LeftSR);
NGB_BTN_CHECK(SW_RIGHT_SL, HidNpadButton_RightSL);
NGB_BTN_CHECK(SW_RIGHT_SR, HidNpadButton_RightSR);

void PadBackend::init() {
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad_);  // player 1 + handheld
    inited_ = true;
}

void PadBackend::poll(platform::SwitchPadState& out) {
    if (!inited_) init();
    padUpdate(&pad_);
    style_set_ = padGetStyleSet(&pad_);
    connected_ = padIsConnected(&pad_);
    handheld_ = padIsHandheld(&pad_);

    out = platform::SwitchPadState{};
    const uint32_t full = HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual;
    if (!connected_ || style_set_ == 0) out.style = platform::PadStyle::None;
    else if (style_set_ & full) out.style = platform::PadStyle::Full;
    else if (style_set_ & HidNpadStyleTag_NpadJoyLeft) out.style = platform::PadStyle::JoyLeft;
    else if (style_set_ & HidNpadStyleTag_NpadJoyRight) out.style = platform::PadStyle::JoyRight;
    else out.style = platform::PadStyle::Full;  // other styles (Pro-like system pads): treat as full, best effort

    out.buttons = padGetButtons(&pad_) & 0x0F0FFFFull;  // bits 0-15 and 24-27 only (pseudo-buttons and others dropped)
    const HidAnalogStickState l = padGetStickPos(&pad_, 0), r = padGetStickPos(&pad_, 1);
    out.lx = l.x; out.ly = l.y; out.rx = r.x; out.ry = r.y;

    if (style_set_ != vib_style_) setup_vibration();
}

void PadBackend::setup_vibration() {
    vib_style_ = style_set_;
    vib_count_ = 0;
    HidNpadIdType id = HidNpadIdType_No1;
    HidNpadStyleTag style;
    if (handheld_ && (style_set_ & HidNpadStyleTag_NpadHandheld)) { id = HidNpadIdType_Handheld; style = HidNpadStyleTag_NpadHandheld; }
    else if (style_set_ & HidNpadStyleTag_NpadJoyDual) style = HidNpadStyleTag_NpadJoyDual;
    else if (style_set_ & HidNpadStyleTag_NpadFullKey) style = HidNpadStyleTag_NpadFullKey;
    else return;  // single Joy-Con rumble: later (needs total_handles = 1)
    if (R_SUCCEEDED(hidInitializeVibrationDevices(vib_, 2, id, style))) vib_count_ = 2;
}

void PadBackend::rumble(const platform::RumbleValue& v) {
    HidVibrationValue hv;
    hv.amp_low = v.amp_low; hv.freq_low = v.freq_low; hv.amp_high = v.amp_high; hv.freq_high = v.freq_high;
    for (int i = 0; i < vib_count_; ++i) hidSendVibrationValue(vib_[i], &hv);
}

}  // namespace ngb::sw
