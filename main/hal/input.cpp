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
            if (gp.connected && gp.kind == DockDeviceKind::Gamepad && gp.state.system) return true;
        }
    }
    return false;
}

bool Input::is_capture_pressed(const DockSnapshot* dock) const {
    if (dock && dock->gamepad_count > 0) {
        for (const auto& gp : dock->gamepads) {
            if (gp.connected && gp.kind == DockDeviceKind::Gamepad && gp.state.capture) return true;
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
            if (!gp.connected || gp.kind != DockDeviceKind::Gamepad) continue;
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
    ext_num_slots_     = 0;
    last_synced_valid_ = false;
    reset_dock_hid();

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
    core_mode_         = CoreInputMode::None;
    ext_num_slots_     = 0;
    prev_basic_        = 0;
    last_synced_valid_ = false;
    for (auto& arr : prev_ext_) arr.fill(0);
    reset_dock_hid();
}

void Input::reset_dock_hid() {
    prev_mouse_btn_.fill(0);
    kb_held_.fill(0);
    hid_had_active_ = false;
}

void Input::sync_fpga(FpgaBus& fpga, const DockSnapshot& dock) {
    if (core_mode_ == CoreInputMode::None) return;
    if (last_synced_valid_ && dock.input_seq == last_synced_seq_ && swap_abxy_ == last_synced_swap_) {
        return;
    }
    last_synced_valid_ = true;
    last_synced_seq_   = dock.input_seq;
    last_synced_swap_  = swap_abxy_;

    switch (core_mode_) {
        case CoreInputMode::None:
            return;

        case CoreInputMode::Legacy: {
            GamepadInput merged{};
            for (const auto& gp : dock.gamepads) {
                if (!gp.connected || gp.kind != DockDeviceKind::Gamepad) continue;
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
                if (!gp.connected || gp.kind != DockDeviceKind::Gamepad) continue;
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
                        if (gp.connected && gp.kind == DockDeviceKind::Gamepad && gp.id == sid) {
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

namespace {

bool is_minimig_core_id(const std::string& id) {
    static constexpr const char kPrefix[] = "apolkosnik.Minimig";
    static constexpr size_t kLen = sizeof(kPrefix) - 1;
    if (id.size() < kLen || id.compare(0, kLen, kPrefix) != 0) return false;
    for (size_t i = kLen; i < id.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(id[i]);
        const bool is_alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!is_alnum) return false;
    }
    return true;
}

} // namespace

void Input::sync_dock_hid(FpgaBus& fpga, UsbDock& usb, const DockSnapshot& dock,
                          const std::string& active_core_id, bool has_focus) {
    if (active_core_id.empty()) return;

    // Fast path: stock dock firmware never reports USB mice or keyboards -> zero SPI overhead.
    if (dock.mouse_count == 0 && dock.keyboard_count == 0 && !hid_had_active_) return;

    const bool is_minimig = is_minimig_core_id(active_core_id);
    const bool is_3do     = (active_core_id == "apolkosnik.3DO");
    if (!is_minimig && !is_3do) return;

    struct MouseTarget {
        uint32_t motion_reg;
        uint32_t button_reg;
        uint32_t wheel_reg;    // 0 if unsupported
        uint32_t conn_bit;
    };
    const std::array<MouseTarget, 2> targets = is_minimig
        ? std::array<MouseTarget, 2>{{
              {0x0000'1030u, 0x0000'1034u, 0x0000'103Cu, 0u},
              {0x0000'1020u, 0x0000'1024u, 0x0000'1028u, (1u << 16)},
          }}
        : std::array<MouseTarget, 2>{{
              {0x0000'1030u, 0x0000'1034u, 0u, 0u},
              {0x0000'1038u, 0x0000'103Cu, 0u, (1u << 16)},
          }};

    if (!has_focus) {
        // Discard any mouse movement while paused and release stuck buttons/keys
        std::array<DockMouseDelta, 2> deltas{};
        if (dock.mouse_count > 0) {
            usb.consume_mouse_deltas(deltas);
        }
        for (size_t m = 0; m < 2; ++m) {
            const uint32_t want_btn = deltas[m].connected ? targets[m].conn_bit : 0u;
            if (prev_mouse_btn_[m] != want_btn) {
                prev_mouse_btn_[m] = want_btn;
                fpga.write_u32(targets[m].button_reg, want_btn);
            }
        }
        if (is_minimig) {
            for (uint32_t w = 0; w < 8; ++w) {
                uint32_t mask = kb_held_[w];
                while (mask != 0) {
                    const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(mask));
                    mask &= (mask - 1u);
                    const uint32_t usage = (w << 5) | bit;
                    fpga.write_u32(0x0000'1038u, usage); // Release (bit 8 = 0)
                }
                kb_held_[w] = 0;
            }
        }
        hid_had_active_ = (dock.mouse_count > 0 || dock.keyboard_count > 0 ||
                           prev_mouse_btn_[0] != 0 || prev_mouse_btn_[1] != 0);
        return;
    }

    bool any_active = false;

    // 1. Sync up to 2 USB/BT mice (dx/dy/wheel accumulated losslessly inside UsbDock)
    if (dock.mouse_count > 0 || prev_mouse_btn_[0] != 0 || prev_mouse_btn_[1] != 0) {
        std::array<DockMouseDelta, 2> deltas{};
        usb.consume_mouse_deltas(deltas);
        for (size_t m = 0; m < 2; ++m) {
            const auto& d = deltas[m];
            const auto& t = targets[m];
            if (d.connected) any_active = true;

            if (d.dx != 0 || d.dy != 0) {
                const int16_t dx16 = static_cast<int16_t>(std::clamp<int32_t>(d.dx, -255, 255));
                const int16_t dy16 = static_cast<int16_t>(std::clamp<int32_t>(d.dy, -255, 255));
                const uint32_t packed = (static_cast<uint32_t>(static_cast<uint16_t>(dy16)) << 16) |
                                         static_cast<uint32_t>(static_cast<uint16_t>(dx16));
                fpga.write_u32(t.motion_reg, packed);
            }

            const uint32_t btn_word = d.connected
                ? (static_cast<uint32_t>(d.buttons & 0x07u) | t.conn_bit)
                : 0u;
            if (btn_word != prev_mouse_btn_[m]) {
                prev_mouse_btn_[m] = btn_word;
                fpga.write_u32(t.button_reg, btn_word);
            }

            if (t.wheel_reg != 0 && d.wheel != 0) {
                const int8_t w8 = static_cast<int8_t>(std::clamp<int32_t>(d.wheel, -127, 127));
                fpga.write_u32(t.wheel_reg, static_cast<uint32_t>(static_cast<uint8_t>(w8)));
            }
        }
    }

    // 2. Sync USB keyboard(s) on Minimig / Minimig040 (0x1038: bit 8 pressed, bits 7:0 HID usage)
    if (is_minimig) {
        std::array<uint32_t, 8> down{};
        for (const auto& gp : dock.gamepads) {
            if (!gp.connected || gp.kind != DockDeviceKind::Keyboard) continue;
            any_active = true;
            const uint8_t mods = static_cast<uint8_t>(gp.state.raw_buttons & 0xFFu);
            for (uint8_t b = 0; b < 8; ++b) {
                if (mods & (1u << b)) {
                    const uint8_t u = static_cast<uint8_t>(0xE0u + b);
                    down[u >> 5] |= (1u << (u & 31u));
                }
            }
            const uint16_t axes[3] = {
                static_cast<uint16_t>(gp.state.axis_lx),
                static_cast<uint16_t>(gp.state.axis_ly),
                static_cast<uint16_t>(gp.state.axis_lz),
            };
            for (uint16_t a : axes) {
                const uint8_t k0 = static_cast<uint8_t>(a & 0xFFu);
                const uint8_t k1 = static_cast<uint8_t>((a >> 8) & 0xFFu);
                if (k0 > 3u) down[k0 >> 5] |= (1u << (k0 & 31u));
                if (k1 > 3u) down[k1 >> 5] |= (1u << (k1 & 31u));
            }
        }

        if (down != kb_held_) {
            // Emit releases first, then presses (matches apolkosnik keyboard.rs)
            for (int pass = 0; pass < 2; ++pass) {
                const bool want_pressed = (pass == 1);
                for (uint32_t w = 0; w < 8; ++w) {
                    uint32_t diff = want_pressed ? (down[w] & ~kb_held_[w]) : (kb_held_[w] & ~down[w]);
                    while (diff != 0) {
                        const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(diff));
                        diff &= (diff - 1u);
                        const uint32_t usage = (w << 5) | bit;
                        fpga.write_u32(0x0000'1038u, (want_pressed ? 0x100u : 0u) | usage);
                    }
                }
            }
            kb_held_ = down;
        }
    }

    hid_had_active_ = any_active;
}

} // namespace gamebub::hal
