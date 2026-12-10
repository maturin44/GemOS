#include "hal/input.hpp"
#include "hal/board_rev4.hpp"

#include <algorithm>
#include <driver/gpio.h>
#include <esp_log.h>

namespace gamebub::hal {

using namespace gamebub::rev4;
static constexpr const char* TAG = "input";

namespace {

constexpr int16_t  STICK_DPAD_THRESHOLD     = 16383; // INT16_MAX / 2 (matches stock input/mod.rs)
constexpr uint32_t DEVICE_TYPE_DIGITAL      = 2u;
constexpr uint32_t DEVICE_TYPE_ANALOG       = 3u;

GamepadInput apply_remap(GamepadInput in, bool swap_abxy) {
    if (swap_abxy) {
        std::swap(in.a, in.b);
        std::swap(in.x, in.y);
    }
    return in;
}

void merge_gamepad_into(GamepadInput& dst, const GamepadInput& src, bool stick_to_dpad) {
    dst.a       |= src.a;
    dst.b       |= src.b;
    dst.x       |= src.x;
    dst.y       |= src.y;
    dst.up      |= src.up;
    dst.down    |= src.down;
    dst.right   |= src.right;
    dst.left    |= src.left;
    dst.system  |= src.system;
    dst.select  |= src.select;
    dst.start   |= src.start;
    dst.capture |= src.capture;
    dst.l1      |= src.l1;
    dst.r1      |= src.r1;
    dst.l2      |= src.l2;
    dst.r2      |= src.r2;
    dst.l3      |= src.l3;
    dst.r3      |= src.r3;
    if (stick_to_dpad) {
        dst.left  |= (src.axis_lx <= -STICK_DPAD_THRESHOLD);
        dst.right |= (src.axis_lx >=  STICK_DPAD_THRESHOLD);
        dst.up    |= (src.axis_ly <= -STICK_DPAD_THRESHOLD);
        dst.down  |= (src.axis_ly >=  STICK_DPAD_THRESHOLD);
    }
}

uint32_t pack_legacy_buttons(const GamepadInput& st) {
    return (st.a      ? (1u << 11) : 0u)
         | (st.b      ? (1u << 10) : 0u)
         | (st.x      ? (1u << 9)  : 0u)
         | (st.y      ? (1u << 8)  : 0u)
         | (st.up     ? (1u << 7)  : 0u)
         | (st.down   ? (1u << 6)  : 0u)
         | (st.left   ? (1u << 5)  : 0u)
         | (st.right  ? (1u << 4)  : 0u)
         | (st.l1     ? (1u << 3)  : 0u)
         | (st.r1     ? (1u << 2)  : 0u)
         | (st.start  ? (1u << 1)  : 0u)
         | (st.select ? (1u << 0)  : 0u);
}

uint32_t pack_buttons_16(const GamepadInput& st) {
    return (st.a      ? (1u << 15) : 0u)
         | (st.b      ? (1u << 14) : 0u)
         | (st.x      ? (1u << 13) : 0u)
         | (st.y      ? (1u << 12) : 0u)
         | (st.up     ? (1u << 11) : 0u)
         | (st.down   ? (1u << 10) : 0u)
         | (st.left   ? (1u << 9)  : 0u)
         | (st.right  ? (1u << 8)  : 0u)
         | (st.l1     ? (1u << 7)  : 0u)
         | (st.r1     ? (1u << 6)  : 0u)
         | (st.l2     ? (1u << 5)  : 0u)
         | (st.r2     ? (1u << 4)  : 0u)
         | (st.l3     ? (1u << 3)  : 0u)
         | (st.r3     ? (1u << 2)  : 0u)
         | (st.start  ? (1u << 1)  : 0u)
         | (st.select ? (1u << 0)  : 0u);
}

uint8_t clamp_stick_i8(int16_t v) {
    int32_t scaled = std::clamp<int32_t>(static_cast<int32_t>(v) / 256, -127, 127);
    return static_cast<uint8_t>(static_cast<int8_t>(scaled));
}

std::array<uint32_t, 3> pack_extended_slot(const DockGamepad& gp, bool swap_abxy) {
    const GamepadInput st = apply_remap(gp.state, swap_abxy);
    const uint32_t dev_type = gp.has_analog ? DEVICE_TYPE_ANALOG : DEVICE_TYPE_DIGITAL;
    const uint32_t word0 = (dev_type << 28) | pack_buttons_16(st);
    const uint32_t word1 = static_cast<uint32_t>(clamp_stick_i8(st.axis_lx))
                         | (static_cast<uint32_t>(clamp_stick_i8(st.axis_ly)) << 8)
                         | (static_cast<uint32_t>(clamp_stick_i8(st.axis_rx)) << 16)
                         | (static_cast<uint32_t>(clamp_stick_i8(st.axis_ry)) << 24);
    const uint8_t trig_l = static_cast<uint8_t>(std::max<int16_t>(0, st.axis_lz) >> 7);
    const uint8_t trig_r = static_cast<uint8_t>(std::max<int16_t>(0, st.axis_rz) >> 7);
    const uint32_t word2 = static_cast<uint32_t>(trig_l) | (static_cast<uint32_t>(trig_r) << 8);
    return {word0, word1, word2};
}

} // namespace

esp_err_t Input::init() {
    gpio_config_t cfg{};
    cfg.pin_bit_mask = (1ULL << PIN_BTN_HOME)
                     | (1ULL << PIN_BTN_VOL_UP)
                     | (1ULL << PIN_BTN_VOL_DOWN);
    cfg.mode         = GPIO_MODE_INPUT;
    cfg.pull_up_en   = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    return gpio_config(&cfg);
}

bool Input::is_home_pressed(const DockSnapshot* dock) const {
    if (gpio_get_level(PIN_BTN_HOME) == 0) return true;
    if (dock && dock->gamepad_count > 0) {
        for (const auto& gp : dock->gamepads) {
            if (gp.connected && gp.state.system) return true;
        }
    }
    return false;
}

bool Input::is_capture_pressed(const DockSnapshot* dock) const {
    if (dock && dock->gamepad_count > 0) {
        for (const auto& gp : dock->gamepads) {
            if (gp.connected && gp.state.capture) return true;
        }
    }
    return false;
}

InputState Input::poll(FpgaBus& fpga, const DockSnapshot* dock) {
    InputState s{};
    uint32_t b = 0;
    if (fpga.read_u32(reg::STATUS_BUTTON, b) == ESP_OK) {
        s.raw_fpga = b;
        s.select = (b & (1u << 0))  != 0;
        s.start  = (b & (1u << 1))  != 0;
        s.r1     = (b & (1u << 2))  != 0;
        s.l1     = (b & (1u << 3))  != 0;
        s.right  = (b & (1u << 4))  != 0;
        s.left   = (b & (1u << 5))  != 0;
        s.down   = (b & (1u << 6))  != 0;
        s.up     = (b & (1u << 7))  != 0;
        s.y      = (b & (1u << 8))  != 0;
        s.x      = (b & (1u << 9))  != 0;
        s.b      = (b & (1u << 10)) != 0;
        s.a      = (b & (1u << 11)) != 0;
    }
    s.home     = (gpio_get_level(PIN_BTN_HOME) == 0);
    s.vol_up   = (gpio_get_level(PIN_BTN_VOL_UP) == 0);
    s.vol_down = (gpio_get_level(PIN_BTN_VOL_DOWN) == 0);

    if (dock && dock->gamepad_count > 0) {
        GamepadInput merged{};
        for (const auto& gp : dock->gamepads) {
            if (!gp.connected) continue;
            merge_gamepad_into(merged, apply_remap(gp.state, swap_abxy_), /*stick_to_dpad=*/true);
        }
        s.a       |= merged.a;
        s.b       |= merged.b;
        s.x       |= merged.x;
        s.y       |= merged.y;
        s.up      |= merged.up;
        s.down    |= merged.down;
        s.left    |= merged.left;
        s.right   |= merged.right;
        s.start   |= merged.start;
        s.select  |= merged.select;
        s.l1      |= merged.l1;
        s.r1      |= merged.r1;
        s.home    |= merged.system;
        s.capture |= merged.capture;
    }

    s.merged_mask = (s.a        ? (1u << 0)  : 0u)
                  | (s.b        ? (1u << 1)  : 0u)
                  | (s.x        ? (1u << 2)  : 0u)
                  | (s.y        ? (1u << 3)  : 0u)
                  | (s.up       ? (1u << 4)  : 0u)
                  | (s.down     ? (1u << 5)  : 0u)
                  | (s.left     ? (1u << 6)  : 0u)
                  | (s.right    ? (1u << 7)  : 0u)
                  | (s.start    ? (1u << 8)  : 0u)
                  | (s.select   ? (1u << 9)  : 0u)
                  | (s.l1       ? (1u << 10) : 0u)
                  | (s.r1       ? (1u << 11) : 0u)
                  | (s.home     ? (1u << 12) : 0u)
                  | (s.capture  ? (1u << 13) : 0u)
                  | (s.vol_up   ? (1u << 14) : 0u)
                  | (s.vol_down ? (1u << 15) : 0u);
    return s;
}

void Input::set_core_runtime_info(FpgaBus& fpga, uint32_t framework_ver, uint32_t input_caps, const DockSnapshot* dock) {
    prev_basic_ = 0;
    for (auto& arr : prev_ext_) arr.fill(0);
    ext_num_slots_ = 0;

    if (framework_ver < 0xB000'0003u) {
        core_mode_ = CoreInputMode::Legacy;
        ESP_LOGI(TAG, "Core input mode: Legacy (fw=0x%08lX)", static_cast<unsigned long>(framework_ver));
    } else {
        const size_t num_slots = std::min<size_t>(input_caps & reg::input_caps::NUM_SLOTS_MASK, 4u);
        const bool is_extended = (input_caps & reg::input_caps::EXTENDED) != 0;
        const bool has_rumble  = (input_caps & reg::input_caps::RUMBLE) != 0;
        ESP_LOGI(TAG, "Core input caps=0x%08lX (slots=%u ext=%d rumble=%d)",
                 static_cast<unsigned long>(input_caps), static_cast<unsigned>(num_slots),
                 is_extended ? 1 : 0, has_rumble ? 1 : 0);
        if (num_slots == 0) {
            core_mode_ = CoreInputMode::None;
        } else if (is_extended) {
            core_mode_     = CoreInputMode::Extended;
            ext_num_slots_ = num_slots;
        } else {
            core_mode_ = CoreInputMode::Basic;
        }
    }

    if (dock) {
        sync_fpga(fpga, *dock);
    }
}

void Input::clear_core_runtime_info() {
    core_mode_     = CoreInputMode::None;
    ext_num_slots_ = 0;
    prev_basic_    = 0;
    for (auto& arr : prev_ext_) arr.fill(0);
}

void Input::sync_fpga(FpgaBus& fpga, const DockSnapshot& dock) {
    switch (core_mode_) {
        case CoreInputMode::None:
            return;

        case CoreInputMode::Legacy: {
            GamepadInput merged{};
            for (const auto& gp : dock.gamepads) {
                if (!gp.connected) continue;
                merge_gamepad_into(merged, apply_remap(gp.state, swap_abxy_), /*stick_to_dpad=*/true);
            }
            const uint32_t packed = pack_legacy_buttons(merged);
            if (packed != prev_basic_) {
                prev_basic_ = packed;
                fpga.write_u32(reg::CTRL_BUTTON_FORCE, packed);
            }
            return;
        }

        case CoreInputMode::Basic: {
            GamepadInput merged{};
            for (const auto& gp : dock.gamepads) {
                if (!gp.connected) continue;
                merge_gamepad_into(merged, apply_remap(gp.state, swap_abxy_), /*stick_to_dpad=*/true);
            }
            const uint32_t packed = pack_buttons_16(merged);
            if (packed != prev_basic_) {
                prev_basic_ = packed;
                fpga.write_u32(reg::CTRL_INPUT_SLOT_BASE, packed);
            }
            return;
        }

        case CoreInputMode::Extended: {
            for (size_t s = 0; s < ext_num_slots_; ++s) {
                std::array<uint32_t, 3> words{0, 0, 0};
                const uint32_t sid = dock.slot_ids[s];
                if (sid != 0) {
                    for (const auto& gp : dock.gamepads) {
                        if (gp.connected && gp.id == sid) {
                            words = pack_extended_slot(gp, swap_abxy_);
                            break;
                        }
                    }
                }
                if (words != prev_ext_[s]) {
                    prev_ext_[s] = words;
                    fpga.write_input_slot(s, words.data());
                }
            }
            return;
        }
    }
}

} // namespace gamebub::hal
