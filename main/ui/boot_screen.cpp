#include "ui/boot_screen.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "core/raii.hpp"
#include "hal/board_rev4.hpp"
#include "net/paged_inflate.hpp"

namespace gamebub::ui {

namespace {

constexpr const char* TAG = "boot_screen";
constexpr int SCREEN_W = 360;
constexpr int SCREEN_H = 240;
constexpr int STRIP_H  = 16;
constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

inline uint16_t pack_rgb(int r, int g, int b) {
    r = std::clamp(r, 0, 255);
    g = std::clamp(g, 0, 255);
    b = std::clamp(b, 0, 255);
    return rev4::rgb888_to_argb1555(static_cast<uint8_t>(r),
                                   static_cast<uint8_t>(g),
                                   static_cast<uint8_t>(b), true);
}

inline uint16_t scale_argb1555(uint16_t px, int gain256) {
    if (gain256 >= 256) return px | 0x8000u;
    if (gain256 <= 0)   return 0x8000u;
    const int r = (((px >> 10) & 0x1Fu) * gain256) >> 8;
    const int g = (((px >>  5) & 0x1Fu) * gain256) >> 8;
    const int b = (((px      ) & 0x1Fu) * gain256) >> 8;
    return static_cast<uint16_t>(0x8000u | ((r & 0x1F) << 10) | ((g & 0x1F) << 5) | (b & 0x1F));
}

inline uint16_t blend_rgb(int r0, int g0, int b0, int r1, int g1, int b1, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const int r = static_cast<int>(r0 + (r1 - r0) * t + 0.5f);
    const int g = static_cast<int>(g0 + (g1 - g0) * t + 0.5f);
    const int b = static_cast<int>(b0 + (b1 - b0) * t + 0.5f);
    return pack_rgb(r, g, b);
}

std::string to_lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ends_with_ci(const std::string& s, const char* ext) {
    const size_t el = std::strlen(ext);
    if (s.size() < el) return false;
    for (size_t i = 0; i < el; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[s.size() - el + i])) !=
            std::tolower(static_cast<unsigned char>(ext[i]))) {
            return false;
        }
    }
    return true;
}

bool file_exists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dir_exists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string strip_ext(const std::string& name) {
    const size_t dot = name.rfind('.');
    return (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
}

std::string prettify_name(std::string s) {
    for (char& c : s) {
        if (c == '_' || c == '-') c = ' ';
    }
    bool cap = true;
    for (char& c : s) {
        if (c == ' ') {
            cap = true;
        } else if (cap) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cap = false;
        }
    }
    if (s.size() > 28) s.resize(28);
    return s;
}

// ============================================================================
// GBS1 Binary Boot Screen Format (Little-Endian)
// ============================================================================
#pragma pack(push, 1)
struct GbsHeader {
    char     magic[4];           // "GBS1"
    uint16_t version;            // 1
    uint16_t width;              // <= 360
    uint16_t height;             // <= 240
    uint16_t fps;                // 1..60
    uint16_t frame_count;        // 1..1200
    uint16_t audio_flags;        // [0] has_audio, [1] stereo, [3:2] rate (0=48k,1=24k,2=16k,3=12k)
    uint32_t audio_offset;       // file offset of raw signed 16-bit PCM bytes
    uint32_t audio_bytes;        // total PCM byte count
    uint32_t audio_delay_ms;     // optional delay before audio playback begins
    uint32_t frame_table_offset; // file offset of frame_count * GbsFrameEntry
    char     title[32];          // optional null-terminated display name
};

struct GbsFrameEntry {
    uint32_t offset;
    uint32_t size;
    uint16_t encoding; // 0 = raw ARGB1555, 1 = RLE16
    uint16_t hold_ms;  // 0 = use 1000/fps, else explicit duration in ms
};
#pragma pack(pop)
static_assert(sizeof(GbsHeader) == 64, "GbsHeader must be 64 bytes");
static_assert(sizeof(GbsFrameEntry) == 12, "GbsFrameEntry must be 12 bytes");

bool read_gbs_header(const std::string& path, GbsHeader& out) {
    core::ScopedFile f(std::fopen(path.c_str(), "rb"));
    if (!f) return false;
    if (std::fread(&out, sizeof(out), 1, f.get()) != 1) return false;
    if (std::memcmp(out.magic, "GBS1", 4) != 0 || out.version != 1) return false;
    if (out.width == 0 || out.width > SCREEN_W || out.height == 0 || out.height > SCREEN_H) return false;
    if (out.frame_count == 0 || out.frame_count > 1200 || out.fps == 0 || out.fps > 60) return false;
    return true;
}

// Optional boot.cfg parser for folder boot screens
struct BootDirConfig {
    std::string name;
    int         fps{20};
    int         duration_ms{2400};
    int         audio_delay_ms{0};
    uint16_t    bg_color{0x8000u}; // opaque black
};

void parse_boot_cfg(const std::string& cfg_path, BootDirConfig& cfg) {
    core::ScopedFile f(std::fopen(cfg_path.c_str(), "r"));
    if (!f) return;
    char line[160];
    while (std::fgets(line, sizeof(line), f.get())) {
        char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == ';' || *p == '\r' || *p == '\n') continue;
        char* eq = std::strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        std::string key(p);
        std::string val(eq + 1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ' || val.back() == '\t')) {
            val.pop_back();
        }
        size_t vs = 0;
        while (vs < val.size() && (val[vs] == ' ' || val[vs] == '\t')) ++vs;
        val.erase(0, vs);
        key = to_lower_copy(key);
        if (key == "name" && !val.empty()) {
            cfg.name = val.substr(0, 28);
        } else if (key == "fps") {
            cfg.fps = std::clamp(std::atoi(val.c_str()), 1, 60);
        } else if (key == "duration_ms") {
            cfg.duration_ms = std::clamp(std::atoi(val.c_str()), 300, 15000);
        } else if (key == "audio_delay_ms") {
            cfg.audio_delay_ms = std::clamp(std::atoi(val.c_str()), 0, 10000);
        } else if (key == "bg" && val.size() >= 6) {
            const char* hex = (val[0] == '#') ? (val.c_str() + 1) : val.c_str();
            unsigned int rgb = 0;
            if (std::sscanf(hex, "%6x", &rgb) == 1) {
                cfg.bg_color = pack_rgb((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
            }
        }
    }
}

// ============================================================================
// Hardware PCM1 FIFO Helper (uses 2 KiB DMA chunk buffer, zero permanent RAM)
// ============================================================================
class PcmSession {
public:
    PcmSession(hal::FpgaBus& fpga, hal::DacTlv320& dac, bool hw_ready, bool muted)
        : fpga_(fpga), dac_(dac), hw_ready_(hw_ready && !muted) {}

    ~PcmSession() { stop(false); }

    bool start(bool stereo, uint32_t rate_bits, uint8_t vol = 0xFF) {
        if (!hw_ready_) return false;
        if (!dma_buf_) {
            dma_buf_ = static_cast<uint32_t*>(
                heap_caps_malloc(kChunkWords * sizeof(uint32_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            if (!dma_buf_) return false;
        }
        stereo_ = stereo;
        rate_bits_ = rate_bits;
        vol_ = vol;
        // Clear FIFO first while disabled, then power up DAC cleanly
        fpga_.write_u32(rev4::reg::pcm_audio::CTRL,
                        rev4::reg::pcm_audio::CTRL_CLEAR | (static_cast<uint32_t>(vol_) << rev4::reg::pcm_audio::VOL_SHIFT));
        dac_.set_power_down(0, false);
        dac_powered_ = true;
        vTaskDelay(pdMS_TO_TICKS(18));
        started_ = true;
        enabled_ = false;
        return true;
    }

    void enable_playback() {
        if (!started_ || enabled_) return;
        const uint32_t ctrl = rev4::reg::pcm_audio::CTRL_EN
                            | (stereo_ ? rev4::reg::pcm_audio::CTRL_STEREO : 0u)
                            | rate_bits_
                            | (static_cast<uint32_t>(vol_) << rev4::reg::pcm_audio::VOL_SHIFT);
        fpga_.write_u32(rev4::reg::pcm_audio::CTRL, ctrl);
        enabled_ = true;
    }

    uint32_t fifo_free_words() {
        if (!started_) return 0;
        uint32_t st = 0;
        if (fpga_.read_u32(rev4::reg::pcm_audio::STATUS, st) != ESP_OK) return 0;
        return (st >> 16) & 0x1FFFu;
    }

    uint32_t fifo_level_words() {
        if (!started_) return 0;
        uint32_t st = 0;
        if (fpga_.read_u32(rev4::reg::pcm_audio::STATUS, st) != ESP_OK) return 0;
        return st & 0x1FFFu;
    }

    bool push_words(const uint32_t* words, size_t count) {
        if (!started_ || !dma_buf_ || count == 0) return false;
        size_t off = 0;
        while (off < count) {
            const size_t n = std::min(count - off, kChunkWords);
            std::memcpy(dma_buf_, words + off, n * sizeof(uint32_t));
            if (fpga_.write_block(10'000'000, hal::WordSize::Bits32, rev4::reg::pcm_audio::DATA_WINDOW,
                                  {reinterpret_cast<const uint8_t*>(dma_buf_), n * sizeof(uint32_t)}) != ESP_OK) {
                return false;
            }
            off += n;
        }
        return true;
    }

    void stop(bool wait_drain) {
        if (started_) {
            if (wait_drain && enabled_) {
                const int64_t deadline = esp_timer_get_time() + 400'000LL;
                while (esp_timer_get_time() < deadline && fifo_level_words() > 0) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
            // Disable playback (hardware decays smoothly to 0 in <1 ms) then clear FIFO
            fpga_.write_u32(rev4::reg::pcm_audio::CTRL,
                            static_cast<uint32_t>(vol_) << rev4::reg::pcm_audio::VOL_SHIFT);
            vTaskDelay(pdMS_TO_TICKS(12));
            fpga_.write_u32(rev4::reg::pcm_audio::CTRL, rev4::reg::pcm_audio::CTRL_CLEAR);
            started_ = false;
            enabled_ = false;
        }
        if (dac_powered_) {
            dac_.set_power_down(0, true);
            dac_powered_ = false;
        }
        if (dma_buf_) {
            heap_caps_free(dma_buf_);
            dma_buf_ = nullptr;
        }
    }

    bool active() const { return started_; }

private:
    static constexpr size_t kChunkWords = 512; // 2 KiB burst chunk
    hal::FpgaBus&   fpga_;
    hal::DacTlv320& dac_;
    bool            hw_ready_{false};
    bool            started_{false};
    bool            enabled_{false};
    bool            dac_powered_{false};
    bool            stereo_{false};
    uint32_t        rate_bits_{rev4::reg::pcm_audio::RATE_24K};
    uint8_t         vol_{0xFF};
    uint32_t*       dma_buf_{nullptr};
};

// ============================================================================
// Streaming WAV File Reader (8/16-bit PCM, Mono/Stereo, Any Rate -> FPGA PCM1)
// ============================================================================
class WavStreamer {
public:
    bool open(const std::string& path) {
        close();
        fp_ = std::fopen(path.c_str(), "rb");
        if (!fp_) return false;

        uint8_t riff[12]{};
        if (std::fread(riff, 1, 12, fp_) != 12 ||
            std::memcmp(riff, "RIFF", 4) != 0 ||
            std::memcmp(riff + 8, "WAVE", 4) != 0) {
            close();
            return false;
        }

        auto rd16 = [](const uint8_t* p) -> uint16_t {
            return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        };
        auto rd32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0])
                 | (static_cast<uint32_t>(p[1]) << 8)
                 | (static_cast<uint32_t>(p[2]) << 16)
                 | (static_cast<uint32_t>(p[3]) << 24);
        };

        bool got_fmt = false;
        bool got_data = false;
        while (!got_data) {
            uint8_t ch[8]{};
            if (std::fread(ch, 1, 8, fp_) != 8) break;
            const uint32_t sz = rd32(ch + 4);
            if (std::memcmp(ch, "fmt ", 4) == 0 && sz >= 16) {
                uint8_t fmt[16]{};
                if (std::fread(fmt, 1, 16, fp_) != 16) break;
                const uint16_t audio_fmt = rd16(fmt + 0);
                channels_   = rd16(fmt + 2);
                src_rate_   = rd32(fmt + 4);
                bits_       = rd16(fmt + 14);
                if (sz > 16) std::fseek(fp_, static_cast<long>(sz - 16), SEEK_CUR);
                if (audio_fmt == 1 && (channels_ == 1 || channels_ == 2) &&
                    (bits_ == 8 || bits_ == 16) && src_rate_ >= 8000 && src_rate_ <= 48000) {
                    got_fmt = true;
                }
            } else if (std::memcmp(ch, "data", 4) == 0) {
                data_rem_ = sz;
                got_data = true;
            } else {
                const uint32_t skip = sz + (sz & 1u);
                if (std::fseek(fp_, static_cast<long>(skip), SEEK_CUR) != 0) break;
            }
        }

        if (!got_fmt || !got_data || data_rem_ == 0) {
            close();
            return false;
        }

        // Choose native FPGA rate when exact, else resample smoothly to 24 kHz
        if (src_rate_ == 48000)      { dst_rate_ = 48000; rate_bits_ = rev4::reg::pcm_audio::RATE_48K; }
        else if (src_rate_ == 24000) { dst_rate_ = 24000; rate_bits_ = rev4::reg::pcm_audio::RATE_24K; }
        else if (src_rate_ == 16000) { dst_rate_ = 16000; rate_bits_ = rev4::reg::pcm_audio::RATE_16K; }
        else if (src_rate_ == 12000) { dst_rate_ = 12000; rate_bits_ = rev4::reg::pcm_audio::RATE_12K; }
        else                         { dst_rate_ = 24000; rate_bits_ = rev4::reg::pcm_audio::RATE_24K; }

        phase_step_q16_ = static_cast<uint32_t>((static_cast<uint64_t>(src_rate_) << 16) / dst_rate_);
        phase_q16_ = 0;
        have_prev_ = false;
        eof_ = false;
        return true;
    }

    void close() {
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
        }
        data_rem_ = 0;
        eof_ = true;
    }

    ~WavStreamer() { close(); }

    bool     is_stereo() const { return channels_ == 2; }
    uint32_t rate_bits() const { return rate_bits_; }
    bool     eof() const { return eof_; }

    // Feeds available space in PCM1 FIFO (up to max_words) without blocking.
    void pump(PcmSession& pcm, uint32_t max_words = 1024) {
        if (eof_ || !fp_ || !pcm.active()) return;
        uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 128) return;
        const uint32_t target = std::min(free_w - 32u, max_words);

        uint32_t words[256];
        uint32_t pushed = 0;
        while (pushed < target && !eof_) {
            const uint32_t batch = std::min<uint32_t>(target - pushed, 256u);
            uint32_t n = 0;
            if (is_stereo()) {
                while (n < batch) {
                    int16_t l = 0, r = 0;
                    if (!next_output_frame(l, r)) break;
                    words[n++] = static_cast<uint16_t>(l) | (static_cast<uint32_t>(static_cast<uint16_t>(r)) << 16);
                }
            } else {
                while (n < batch) {
                    int16_t s0 = 0, s1 = 0, dummy = 0;
                    if (!next_output_frame(s0, dummy)) break;
                    if (!next_output_frame(s1, dummy)) s1 = 0;
                    words[n++] = static_cast<uint16_t>(s0) | (static_cast<uint32_t>(static_cast<uint16_t>(s1)) << 16);
                }
            }
            if (n == 0) break;
            pcm.push_words(words, n);
            pcm.enable_playback();
            pushed += n;
        }
    }

private:
    bool read_src_frame(int16_t& l, int16_t& r) {
        const uint32_t frame_bytes = static_cast<uint32_t>(channels_) * (bits_ / 8u);
        if (data_rem_ < frame_bytes) {
            eof_ = true;
            return false;
        }
        uint8_t raw[4]{};
        if (std::fread(raw, 1, frame_bytes, fp_) != frame_bytes) {
            eof_ = true;
            return false;
        }
        data_rem_ -= frame_bytes;
        if (bits_ == 16) {
            l = static_cast<int16_t>(raw[0] | (static_cast<uint16_t>(raw[1]) << 8));
            r = (channels_ == 2) ? static_cast<int16_t>(raw[2] | (static_cast<uint16_t>(raw[3]) << 8)) : l;
        } else {
            l = static_cast<int16_t>((static_cast<int>(raw[0]) - 128) << 8);
            r = (channels_ == 2) ? static_cast<int16_t>((static_cast<int>(raw[1]) - 128) << 8) : l;
        }
        return true;
    }

    bool next_output_frame(int16_t& l, int16_t& r) {
        if (src_rate_ == dst_rate_) {
            return read_src_frame(l, r);
        }
        if (!have_prev_) {
            if (!read_src_frame(prev_l_, prev_r_)) return false;
            if (!read_src_frame(curr_l_, curr_r_)) {
                curr_l_ = prev_l_;
                curr_r_ = prev_r_;
            }
            have_prev_ = true;
        }
        while (phase_q16_ >= 65536u) {
            phase_q16_ -= 65536u;
            prev_l_ = curr_l_;
            prev_r_ = curr_r_;
            if (!read_src_frame(curr_l_, curr_r_)) return false;
        }
        const int32_t frac = static_cast<int32_t>(phase_q16_);
        l = static_cast<int16_t>(prev_l_ + (((curr_l_ - prev_l_) * frac) >> 16));
        r = static_cast<int16_t>(prev_r_ + (((curr_r_ - prev_r_) * frac) >> 16));
        phase_q16_ += phase_step_q16_;
        return true;
    }

    FILE*    fp_{nullptr};
    uint16_t channels_{1};
    uint16_t bits_{16};
    uint32_t src_rate_{24000};
    uint32_t dst_rate_{24000};
    uint32_t rate_bits_{rev4::reg::pcm_audio::RATE_24K};
    uint32_t data_rem_{0};
    uint32_t phase_q16_{0};
    uint32_t phase_step_q16_{65536};
    int16_t  prev_l_{0}, prev_r_{0}, curr_l_{0}, curr_r_{0};
    bool     have_prev_{false};
    bool     eof_{true};
};

// ============================================================================
// Strip Buffer RAII Guard (11.5 KiB DMA buffer)
// ============================================================================
struct StripBuf {
    uint16_t* ptr{nullptr};
    StripBuf() {
        ptr = static_cast<uint16_t*>(
            heap_caps_malloc(SCREEN_W * STRIP_H * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    }
    ~StripBuf() {
        if (ptr) heap_caps_free(ptr);
    }
    explicit operator bool() const { return ptr != nullptr; }
};

void flush_overlay_strip(hal::FpgaBus& fpga, const uint16_t* strip, int sy) {
    const int rows = std::min(STRIP_H, SCREEN_H - sy);
    if (rows <= 0) return;
    const uint32_t byte_off = static_cast<uint32_t>(sy * SCREEN_W) * sizeof(uint16_t);
    fpga.write_overlay(byte_off, {strip, static_cast<size_t>(rows * SCREEN_W)});
}

// ============================================================================
// Built-in "GemOS Advance" Sample Boot (GBA-style animation + authentic chime)
// ============================================================================

// Bold 5x7 geometric uppercase/mixed glyphs for "GAME BUB", "ADVANCE", and "GemOS"
struct Glyph5x7 {
    char    ch;
    uint8_t rows[7]; // 5 bits [4:0], bit 4 is leftmost pixel
};

static constexpr Glyph5x7 kAdvanceGlyphs[] = {
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } },
    { 'A', { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } },
    { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'D', { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E } },
    { 'V', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 } },
    { 'N', { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'e', { 0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E } },
    { 'm', { 0x00, 0x00, 0x1A, 0x15, 0x15, 0x15, 0x11 } },
    { ' ', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
};

const uint8_t* find_glyph(char ch) {
    for (const auto& g : kAdvanceGlyphs) {
        if (g.ch == ch) return g.rows;
    }
    return nullptr;
}

// Synthesizes 1 stereo frame of the GBA-style startup audio at 24 kHz:
//   0.14s..1.05s: airy ascending crystalline shimmer swirl following the tumbling letters
//   1.15s..2.55s: iconic GBA two-note glassy bell/EP chime ("ba-DING!": G5 -> C6+G6+C7)
void synth_advance_audio_frame(uint32_t sample_idx, int16_t& out_l, int16_t& out_r) {
    constexpr float kFs = 24000.0f;
    const float t = static_cast<float>(sample_idx) / kFs;
    float sig_l = 0.0f;
    float sig_r = 0.0f;

    // 1. Subtle crystalline letter-tumble sparkle arpeggio (0.14s .. 1.05s)
    static constexpr float kSparkleNotes[7] = {
        523.25f, 659.25f, 783.99f, 1046.50f, 1174.66f, 1318.51f, 1567.98f
    };
    for (int i = 0; i < 7; ++i) {
        const float dt = t - (0.14f + i * 0.085f);
        if (dt >= 0.0f && dt < 0.24f) {
            const float env = std::min(1.0f, dt / 0.008f) * std::exp(-dt * 15.0f) * 0.095f;
            const float ph  = kTwoPi * kSparkleNotes[i] * dt;
            const float s   = (std::sin(ph) + 0.30f * std::sin(2.0f * ph)) * env;
            const float pan = 0.25f + 0.50f * (static_cast<float>(i) / 6.0f); // pan L -> R
            sig_l += s * (1.0f - pan);
            sig_r += s * pan;
        }
    }

    // 2. Iconic GBA Landing Chime ("ba-DING!"):
    //    Note A @ 1.12s: warm glassy G5 (783.99 Hz) lead-in ping
    //    Note B @ 1.235s: bright sparkling C6 + G6 + C7 FM-bell/EP chime ringing out
    const float dt_a = t - 1.120f;
    if (dt_a >= 0.0f && dt_a < 0.45f) {
        const float atk = std::min(1.0f, dt_a / 0.004f);
        const float env = atk * std::exp(-dt_a * 11.5f) * 0.34f;
        const float fm  = 1.4f * std::exp(-dt_a * 42.0f);
        const float w1  = kTwoPi * 783.99f * dt_a;   // G5
        const float w2  = kTwoPi * 1567.98f * dt_a;  // G6
        const float tone = std::sin(w1 + fm * std::sin(3.0f * w1)) * 0.78f
                         + std::sin(w2) * 0.22f * std::exp(-dt_a * 8.0f);
        sig_l += tone * env * 0.96f;
        sig_r += tone * env * 1.04f;
    }

    const float dt_b = t - 1.235f;
    if (dt_b >= 0.0f && dt_b < 1.45f) {
        const float atk   = std::min(1.0f, dt_b / 0.003f);
        const float env1  = atk * std::exp(-dt_b * 3.1f);  // warm ringing tail
        const float env2  = atk * std::exp(-dt_b * 5.2f);  // brighter upper partials
        const float fm_ix = 2.1f * std::exp(-dt_b * 36.0f); // crisp glossy bell strike

        // Slight stereo chorus detune for rich authentic hardware sheen
        const float wc_l = kTwoPi * (1046.50f - 0.9f) * dt_b; // C6
        const float wc_r = kTwoPi * (1046.50f + 0.9f) * dt_b;
        const float wg_l = kTwoPi * (1567.98f + 1.1f) * dt_b; // G6
        const float wg_r = kTwoPi * (1567.98f - 1.1f) * dt_b;
        const float wh   = kTwoPi * 2093.00f * dt_b;          // C7 shimmer

        const float bell_l = std::sin(wc_l + fm_ix * std::sin(3.5f * wc_l)) * 0.56f * env1
                           + std::sin(2.0f * wc_l) * 0.16f * env2
                           + std::sin(wg_l + 0.6f * fm_ix * std::sin(2.0f * wg_l)) * 0.22f * env2
                           + std::sin(wh) * 0.12f * atk * std::exp(-dt_b * 7.5f);

        const float bell_r = std::sin(wc_r + fm_ix * std::sin(3.5f * wc_r)) * 0.56f * env1
                           + std::sin(2.0f * wc_r) * 0.16f * env2
                           + std::sin(wg_r + 0.6f * fm_ix * std::sin(2.0f * wg_r)) * 0.22f * env2
                           + std::sin(wh) * 0.12f * atk * std::exp(-dt_b * 7.5f);

        sig_l += bell_l * 0.58f;
        sig_r += bell_r * 0.58f;
    }

    // Soft master fade-out at end (2.55s..2.70s) to guarantee exact 0
    if (t > 2.55f) {
        const float fade = std::clamp((2.70f - t) / 0.15f, 0.0f, 1.0f);
        sig_l *= fade;
        sig_r *= fade;
    }

    const int il = static_cast<int>(std::clamp(sig_l, -0.96f, 0.96f) * 31000.0f);
    const int ir = static_cast<int>(std::clamp(sig_r, -0.96f, 0.96f) * 31000.0f);
    out_l = static_cast<int16_t>(il);
    out_r = static_cast<int16_t>(ir);
}

void play_gemos_advance(hal::FpgaBus& fpga,
                        hal::DacTlv320& dac,
                        bool pcm_audio_ready,
                        bool audio_muted,
                        const BootPlayCallbacks& cbs) {
    StripBuf strip;
    if (!strip) return;

    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    const bool audio_on = pcm.start(/*stereo=*/true, rev4::reg::pcm_audio::RATE_24K, 0xF0);
    uint32_t audio_sample_cursor = 0;
    constexpr uint32_t kTotalAudioSamples = 24000u * 275u / 100u; // 2.75 s

    auto pump_audio = [&]() {
        if (!audio_on || audio_sample_cursor >= kTotalAudioSamples) return;
        const uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 192) return;
        const uint32_t to_gen = std::min<uint32_t>({free_w - 64u, 768u, kTotalAudioSamples - audio_sample_cursor});
        uint32_t buf[256];
        uint32_t done = 0;
        while (done < to_gen) {
            const uint32_t n = std::min<uint32_t>(to_gen - done, 256u);
            for (uint32_t i = 0; i < n; ++i) {
                int16_t l = 0, r = 0;
                synth_advance_audio_frame(audio_sample_cursor++, l, r);
                buf[i] = static_cast<uint16_t>(l) | (static_cast<uint32_t>(static_cast<uint16_t>(r)) << 16);
            }
            pcm.push_words(buf, n);
            pcm.enable_playback();
            done += n;
        }
    };

    // Pre-fill ~100 ms of audio right before frame 0 so frame 0 and audio start in exact lockstep
    pump_audio();

    static constexpr const char* kWord = "GAME BUB";
    static constexpr int kWordLen = 8;
    // GBA rainbow flash colors per letter as they tumble in
    static constexpr uint8_t kLetterRGB[8][3] = {
        { 255,  72,  88 }, // G - coral red
        { 255, 168,  32 }, // A - amber gold
        {  48, 206, 120 }, // M - emerald
        {  36, 188, 245 }, // E - sky cyan
        { 255, 255, 255 }, // space
        { 168,  88, 248 }, // B - violet
        { 248,  82, 196 }, // U - magenta
        {  48, 132, 255 }, // B - cobalt
    };

    // Compute X positions for "GAME BUB" (each 5x7 glyph scaled 5x -> 25x35 px)
    int letter_x[kWordLen]{};
    {
        int cur_x = 58;
        for (int i = 0; i < kWordLen; ++i) {
            letter_x[i] = cur_x;
            cur_x += (kWord[i] == ' ') ? 18 : 31;
        }
    }

    const int64_t t0_us = esp_timer_get_time();
    constexpr float kTotalSec = 2.75f;
    bool skip = false;

    while (!skip) {
        const float t = static_cast<float>(esp_timer_get_time() - t0_us) / 1'000'000.0f;
        if (t >= kTotalSec) break;

        pump_audio();
        if (cbs.poll_dock) cbs.poll_dock();
        if (cbs.poll_skip && cbs.poll_skip()) {
            skip = true;
            break;
        }

        // Global fade envelope (0..0.13s fade in from black, 2.50..2.75s fade out to black)
        float master_fade = 1.0f;
        if (t < 0.13f)       master_fade = t / 0.13f;
        else if (t > 2.50f)  master_fade = std::max(0.0f, (kTotalSec - t) / 0.25f);
        const int fade256 = std::clamp(static_cast<int>(master_fade * 256.0f + 0.5f), 0, 256);

        // Background: crisp GBA pearl-white (#F6F7FC)
        const uint16_t bg_px = scale_argb1555(pack_rgb(246, 247, 252), fade256);

        // Rainbow beam position sweeping across GAME BUB (0.74s .. 1.14s)
        const bool beam_active = (t >= 0.72f && t <= 1.22f);
        const float beam_x = 30.0f + ((t - 0.72f) / 0.44f) * 320.0f;

        // Swoosh ribbon progress (0.78s .. 1.15s)
        const float swoosh_prog = std::clamp((t - 0.78f) / 0.37f, 0.0f, 1.0f);

        // "GemOS" landing badge (pops in cleanly right when the chime hits @ 1.12s)
        const bool gemos_visible = (t >= 1.12f);
        const float gemos_age = t - 1.12f;
        const float gemos_alpha = gemos_visible ? std::clamp(gemos_age / 0.09f, 0.0f, 1.0f) : 0.0f;
        const float gemos_flash = (gemos_visible && gemos_age < 0.22f) ? (1.0f - gemos_age / 0.22f) : 0.0f;

        // Precompute per-letter animation state for this frame
        struct LetterAnim {
            bool  vis;
            int   y0;
            float scale;
            int   r, g, b;
        } lanim[kWordLen]{};

        int letter_order = 0;
        for (int i = 0; i < kWordLen; ++i) {
            if (kWord[i] == ' ') continue;
            const float lt = t - (0.14f + letter_order * 0.072f);
            ++letter_order;
            if (lt < 0.0f) {
                lanim[i].vis = false;
                continue;
            }
            lanim[i].vis = true;
            // Elastic spring drop + bounce into y = 76
            const float p = std::min(1.0f, lt / 0.26f);
            const float bounce = (p < 1.0f)
                ? (-std::cos(p * kPi * 1.5f) * std::exp(-p * 3.4f) * 38.0f)
                : 0.0f;
            lanim[i].y0 = 76 - static_cast<int>(bounce);
            lanim[i].scale = (p < 0.35f) ? (0.55f + (p / 0.35f) * 0.55f)
                                         : (p < 0.70f ? (1.10f - ((p - 0.35f) / 0.35f) * 0.10f) : 1.0f);

            // Transition from vibrant rainbow jewel color to deep GBA royal indigo (#202B8A)
            const float settle = std::clamp((lt - 0.08f) / 0.24f, 0.0f, 1.0f);
            lanim[i].r = static_cast<int>(kLetterRGB[i][0] + (32  - kLetterRGB[i][0]) * settle);
            lanim[i].g = static_cast<int>(kLetterRGB[i][1] + (43  - kLetterRGB[i][1]) * settle);
            lanim[i].b = static_cast<int>(kLetterRGB[i][2] + (138 - kLetterRGB[i][2]) * settle);
        }

        // Render frame in 16-row strips directly to FPGA overlay
        for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
            const int rows = std::min(STRIP_H, SCREEN_H - sy);
            std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, bg_px);

            auto put_px = [&](int x, int y, uint16_t c) {
                if (x < 0 || x >= SCREEN_W || y < sy || y >= sy + rows) return;
                strip.ptr[(y - sy) * SCREEN_W + x] = scale_argb1555(c, fade256);
            };

            // 1. Subtle soft GBA-style diagonal light sheen behind wordmark while beam sweeps
            if (beam_active && sy < 156 && (sy + rows) > 56) {
                for (int dy = 0; dy < rows; ++dy) {
                    const int y = sy + dy;
                    if (y < 58 || y > 154) continue;
                    const float cx = beam_x - (y - 104) * 0.45f;
                    const int x_lo = std::max(0, static_cast<int>(cx - 28));
                    const int x_hi = std::min(SCREEN_W - 1, static_cast<int>(cx + 28));
                    for (int x = x_lo; x <= x_hi; ++x) {
                        const float d = std::fabs(x - cx) / 28.0f;
                        const float glow = (1.0f - d) * (1.0f - d) * 0.35f;
                        const int rr = static_cast<int>(246 + (255 - 246) * glow);
                        const int gg = static_cast<int>(247 - 26 * glow);
                        const int bb = static_cast<int>(252);
                        strip.ptr[dy * SCREEN_W + x] = scale_argb1555(pack_rgb(rr, gg, bb), fade256);
                    }
                }
            }

            // 2. "GAME BUB" bold italic letters (5x7 * 5 = 25x35 px)
            for (int i = 0; i < kWordLen; ++i) {
                if (!lanim[i].vis || kWord[i] == ' ') continue;
                const uint8_t* glyph = find_glyph(kWord[i]);
                if (!glyph) continue;
                const int gh = static_cast<int>(35.0f * lanim[i].scale);
                const int gw = static_cast<int>(25.0f * lanim[i].scale);
                const int x0 = letter_x[i] + (25 - gw) / 2;
                const int y0 = lanim[i].y0 + (35 - gh) / 2;
                if (y0 + gh + 3 < sy || y0 - 2 >= sy + rows) continue;

                for (int py = 0; py < gh; ++py) {
                    const int y = y0 + py;
                    if (y < sy - 2 || y >= sy + rows) continue;
                    const int gy = std::clamp((py * 7) / std::max(1, gh), 0, 6);
                    const uint8_t row_bits = glyph[gy];
                    const int slant = (gh - py) / 4; // Classic GBA rightward italic slant

                    for (int px = 0; px < gw; ++px) {
                        const int gx = std::clamp((px * 5) / std::max(1, gw), 0, 4);
                        if (!(row_bits & (1u << (4 - gx)))) continue;
                        const int x = x0 + px + slant;

                        // Soft lavender drop shadow (+2, +2)
                        put_px(x + 2, y + 2, pack_rgb(206, 210, 232));

                        // Letter pixel color (+ rainbow prism highlight when beam crosses it)
                        int r = lanim[i].r;
                        int g = lanim[i].g;
                        int b = lanim[i].b;
                        // Subtle top-to-bottom glossy gradient
                        const int grad = (py * 24) / std::max(1, gh);
                        r = std::min(255, r + (14 - grad / 2));
                        g = std::min(255, g + (18 - grad / 2));
                        b = std::min(255, b + (28 - grad / 2));

                        if (beam_active) {
                            const float bd = std::fabs(static_cast<float>(x) - (beam_x - (y - 96) * 0.45f));
                            if (bd < 24.0f) {
                                const float k = 1.0f - bd / 24.0f;
                                // Rainbow spectral highlight crest
                                const float hue = std::clamp((x - 50.0f) / 260.0f, 0.0f, 1.0f);
                                const int hr = static_cast<int>(140 + 115 * std::sin(hue * kTwoPi));
                                const int hg = static_cast<int>(140 + 115 * std::sin(hue * kTwoPi + 2.1f));
                                const int hb = static_cast<int>(140 + 115 * std::sin(hue * kTwoPi + 4.2f));
                                r = static_cast<int>(r + (hr - r) * k * 0.85f + 70.0f * k * k);
                                g = static_cast<int>(g + (hg - g) * k * 0.85f + 70.0f * k * k);
                                b = static_cast<int>(b + (hb - b) * k * 0.85f + 70.0f * k * k);
                            }
                        }
                        put_px(x, y, pack_rgb(r, g, b));
                    }
                }
            }

            // 3. Sleek GBA-style curved gradient swoosh ribbon + "ADVANCE" subtitle (y = 122..148)
            if (swoosh_prog > 0.0f && sy < 152 && (sy + rows) > 118) {
                const int x_end = 52 + static_cast<int>(swoosh_prog * 256.0f);
                for (int x = 52; x <= x_end; ++x) {
                    const float u = static_cast<float>(x - 52) / 256.0f;
                    // Graceful shallow arch curving right and tapering at both tips
                    const float yc = 135.0f - 6.0f * std::sin(u * kPi);
                    const float half_h = 1.2f + 3.2f * std::sin(u * kPi);
                    const int y_lo = static_cast<int>(yc - half_h);
                    const int y_hi = static_cast<int>(yc + half_h);
                    for (int y = y_lo; y <= y_hi; ++y) {
                        if (y < sy || y >= sy + rows) continue;
                        // Royal indigo -> vibrant violet -> magenta-cyan tip gradient
                        const uint16_t rc = blend_rgb(48, 62, 168, 178, 64, 212, u);
                        put_px(x, y, rc);
                    }
                }

                // Bright sparkle glint at swoosh tip while animating
                if (swoosh_prog > 0.05f && swoosh_prog < 0.99f) {
                    const float u = swoosh_prog;
                    const int gx = x_end;
                    const int gy = static_cast<int>(135.0f - 6.0f * std::sin(u * kPi));
                    for (int k = -7; k <= 7; ++k) {
                        put_px(gx + k, gy, pack_rgb(255, 255, 255));
                        put_px(gx, gy + k, pack_rgb(255, 240, 180));
                    }
                    for (int k = -4; k <= 4; ++k) {
                        put_px(gx + k, gy + k, pack_rgb(160, 235, 255));
                        put_px(gx + k, gy - k, pack_rgb(255, 170, 240));
                    }
                }

                // Crisp tracked italic "ADVANCE" riding across the ribbon once ribbon passes
                static constexpr const char* kSub = "ADVANCE";
                for (int si = 0; si < 7; ++si) {
                    const int sx = 122 + si * 17;
                    if (sx + 10 > x_end) continue;
                    const uint8_t* g = find_glyph(kSub[si]);
                    if (!g) continue;
                    for (int py = 0; py < 14; ++py) {
                        const int y = 126 + py;
                        if (y < sy || y >= sy + rows) continue;
                        const uint8_t bits = g[py / 2];
                        const int sl = (14 - py) / 4;
                        for (int px = 0; px < 10; ++px) {
                            if (bits & (1u << (4 - (px / 2)))) {
                                put_px(sx + px + sl + 1, y + 1, pack_rgb(30, 36, 98));
                                put_px(sx + px + sl,     y,     pack_rgb(255, 255, 255));
                            }
                        }
                    }
                }
            }

            // 4. "GemOS" landing badge (in the iconic "Nintendo" position @ y = 166..196)
            if (gemos_visible && sy < 204 && (sy + rows) > 158) {
                // Sleek rounded pill frame (x = 114..246, y = 166..196)
                const int px0 = 114, px1 = 246, py0 = 166, py1 = 196;
                const int r_pill = 13;
                const int fg_r = static_cast<int>(246 + (34  - 246) * gemos_alpha);
                const int fg_g = static_cast<int>(247 + (40  - 247) * gemos_alpha);
                const int fg_b = static_cast<int>(252 + (116 - 252) * gemos_alpha);
                const int ac_r = static_cast<int>(246 + (214 - 246) * gemos_alpha);
                const int ac_g = static_cast<int>(247 + (38  - 247) * gemos_alpha);
                const int ac_b = static_cast<int>(252 + (94  - 252) * gemos_alpha);

                for (int y = std::max(py0, sy); y <= std::min(py1, sy + rows - 1); ++y) {
                    const int dy_c = (y < py0 + r_pill) ? (py0 + r_pill - y)
                                   : (y > py1 - r_pill) ? (y - (py1 - r_pill)) : 0;
                    const int inset = (dy_c > 0)
                        ? (r_pill - static_cast<int>(std::sqrt(static_cast<float>(r_pill * r_pill - dy_c * dy_c)) + 0.5f))
                        : 0;
                    const int xl = px0 + inset;
                    const int xr = px1 - inset;
                    // Draw 2px crisp pill outline
                    const bool top_bot = (y <= py0 + 1 || y >= py1 - 1);
                    for (int x = xl; x <= xr; ++x) {
                        if (top_bot || x <= xl + 1 || x >= xr - 1) {
                            put_px(x, y, pack_rgb(fg_r, fg_g, fg_b));
                        }
                    }
                }

                // Render crisp "GemOS" letters inside the pill (5x7 * 2 -> 10x14 px + bold 3px stroke)
                static constexpr const char* kBrand = "GemOS";
                for (int bi = 0; bi < 5; ++bi) {
                    const uint8_t* g = find_glyph(kBrand[bi]);
                    if (!g) continue;
                    const int bx = 135 + bi * 19;
                    const bool is_os = (bi >= 3); // Highlight "OS" in crisp ruby-magenta accent
                    const int cr = is_os ? ac_r : fg_r;
                    const int cg = is_os ? ac_g : fg_g;
                    const int cb = is_os ? ac_b : fg_b;
                    for (int py = 0; py < 16; ++py) {
                        const int y = 173 + py;
                        if (y < sy || y >= sy + rows) continue;
                        const uint8_t bits = g[(py * 7) / 16];
                        for (int px = 0; px < 14; ++px) {
                            const int gx = (px * 5) / 14;
                            if (bits & (1u << (4 - gx))) {
                                put_px(bx + px, y, pack_rgb(cr, cg, cb));
                            }
                        }
                    }
                }

                // Bright star glint at top-right of the GemOS badge right as the chime hits
                if (gemos_flash > 0.01f) {
                    const int sx = 244, sy_star = 168;
                    const int arm = static_cast<int>(12.0f * gemos_flash);
                    const uint16_t star_c = blend_rgb(246, 247, 252, 255, 224, 96, gemos_flash);
                    for (int k = -arm; k <= arm; ++k) {
                        put_px(sx + k, sy_star, star_c);
                        put_px(sx, sy_star + k, star_c);
                    }
                    const int darm = arm / 2;
                    for (int k = -darm; k <= darm; ++k) {
                        put_px(sx + k, sy_star + k, pack_rgb(255, 255, 255));
                        put_px(sx + k, sy_star - k, pack_rgb(255, 255, 255));
                    }
                }
            }

            flush_overlay_strip(fpga, strip.ptr, sy);
        }

        // Maintain silky ~45-60 FPS pacing while keeping PCM FIFO fed
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    pcm.stop(!skip);
}

// ============================================================================
// GBS1 Animated Boot Screen Player (Zero Full-Frame Heap, Strip-Decoded RLE16)
// ============================================================================
bool play_gbs_file(const std::string& gbs_path,
                   const std::string& fallback_wav_path,
                   hal::FpgaBus& fpga,
                   hal::DacTlv320& dac,
                   bool pcm_audio_ready,
                   bool audio_muted,
                   const BootPlayCallbacks& cbs) {
    GbsHeader hdr{};
    if (!read_gbs_header(gbs_path, hdr)) {
        ESP_LOGW(TAG, "Invalid GBS1 header: %s", gbs_path.c_str());
        return false;
    }

    core::ScopedFile vid_fp(std::fopen(gbs_path.c_str(), "rb"));
    if (!vid_fp) return false;

    std::vector<GbsFrameEntry> frames(hdr.frame_count);
    if (std::fseek(vid_fp.get(), static_cast<long>(hdr.frame_table_offset), SEEK_SET) != 0 ||
        std::fread(frames.data(), sizeof(GbsFrameEntry), hdr.frame_count, vid_fp.get()) != hdr.frame_count) {
        ESP_LOGW(TAG, "Failed reading GBS1 frame table: %s", gbs_path.c_str());
        return false;
    }

    StripBuf strip;
    if (!strip) return false;

    // Optional embedded PCM audio stream (separate FILE handle so video seeks never disturb audio)
    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    core::ScopedFile aud_fp;
    WavStreamer wav;
    bool use_embedded_aud = false;
    bool use_wav_aud = false;
    uint32_t emb_rem = 0;
    uint32_t aud_delay_ms = hdr.audio_delay_ms;

    if ((hdr.audio_flags & 1u) && hdr.audio_bytes >= 4 && pcm_audio_ready && !audio_muted) {
        aud_fp = core::ScopedFile(std::fopen(gbs_path.c_str(), "rb"));
        if (aud_fp && std::fseek(aud_fp.get(), static_cast<long>(hdr.audio_offset), SEEK_SET) == 0) {
            const bool stereo = (hdr.audio_flags & 2u) != 0;
            const uint32_t rate_bits = ((hdr.audio_flags >> 2) & 3u) << 2;
            if (pcm.start(stereo, rate_bits, 0xFF)) {
                emb_rem = hdr.audio_bytes & ~3u;
                use_embedded_aud = true;
            }
        }
    } else if (!fallback_wav_path.empty() && pcm_audio_ready && !audio_muted) {
        if (wav.open(fallback_wav_path) && pcm.start(wav.is_stereo(), wav.rate_bits(), 0xFF)) {
            use_wav_aud = true;
        }
    }

    const int64_t t0_us = esp_timer_get_time();
    auto pump_audio = [&]() {
        const int64_t elapsed_ms = (esp_timer_get_time() - t0_us) / 1000LL;
        if (elapsed_ms < static_cast<int64_t>(aud_delay_ms)) return;
        if (use_embedded_aud && emb_rem >= 4) {
            const uint32_t free_w = pcm.fifo_free_words();
            if (free_w < 128) return;
            const uint32_t want_w = std::min<uint32_t>({free_w - 32u, 512u, emb_rem / 4u});
            uint32_t buf[256];
            uint32_t done = 0;
            while (done < want_w) {
                const uint32_t n = std::min<uint32_t>(want_w - done, 256u);
                const size_t got = std::fread(buf, 4, n, aud_fp.get());
                if (got == 0) { emb_rem = 0; break; }
                pcm.push_words(buf, got);
                pcm.enable_playback();
                emb_rem -= static_cast<uint32_t>(got * 4u);
                done += static_cast<uint32_t>(got);
            }
        } else if (use_wav_aud) {
            wav.pump(pcm);
        }
    };

    const int ox = (SCREEN_W - static_cast<int>(hdr.width)) / 2;
    const int oy = (SCREEN_H - static_cast<int>(hdr.height)) / 2;
    const uint32_t default_ms = std::max<uint32_t>(16u, 1000u / hdr.fps);

    // Small 1 KiB read buffer for streaming RLE16/RAW without large mallocs
    uint8_t io_buf[1024];
    bool skip = false;

    for (uint16_t fi = 0; fi < hdr.frame_count && !skip; ++fi) {
        const auto& fe = frames[fi];
        const int64_t frame_t0 = esp_timer_get_time();
        pump_audio();

        if (std::fseek(vid_fp.get(), static_cast<long>(fe.offset), SEEK_SET) != 0) break;
        uint32_t file_rem = fe.size;
        size_t buf_pos = 0, buf_len = 0;
        auto read_byte = [&](uint8_t& out) -> bool {
            if (buf_pos >= buf_len) {
                if (file_rem == 0) return false;
                const size_t want = std::min<size_t>(sizeof(io_buf), file_rem);
                buf_len = std::fread(io_buf, 1, want, vid_fp.get());
                buf_pos = 0;
                if (buf_len == 0) { file_rem = 0; return false; }
                file_rem -= static_cast<uint32_t>(buf_len);
            }
            out = io_buf[buf_pos++];
            return true;
        };
        auto read_u16 = [&](uint16_t& out) -> bool {
            uint8_t b0 = 0, b1 = 0;
            if (!read_byte(b0) || !read_byte(b1)) return false;
            out = static_cast<uint16_t>(b0 | (static_cast<uint16_t>(b1) << 8));
            return true;
        };

        // RLE decoder state across strips
        int      rle_rem = 0;
        bool     rle_is_run = false;
        uint16_t rle_val = 0x8000u;

        auto next_src_pixel = [&]() -> uint16_t {
            if (fe.encoding == 0) {
                uint16_t px = 0x8000u;
                read_u16(px);
                return px | 0x8000u;
            }
            if (rle_rem <= 0) {
                uint8_t ctrl = 0;
                if (!read_byte(ctrl)) return 0x8000u;
                rle_is_run = (ctrl & 0x80u) != 0;
                rle_rem    = (ctrl & 0x7Fu) + 1;
                if (rle_is_run) {
                    if (!read_u16(rle_val)) rle_val = 0x8000u;
                    rle_val |= 0x8000u;
                }
            }
            --rle_rem;
            if (rle_is_run) return rle_val;
            uint16_t px = 0x8000u;
            read_u16(px);
            return px | 0x8000u;
        };

        for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
            const int rows = std::min(STRIP_H, SCREEN_H - sy);
            std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, static_cast<uint16_t>(0x8000u));
            for (int dy = 0; dy < rows; ++dy) {
                const int y = sy + dy;
                if (y < oy || y >= oy + static_cast<int>(hdr.height)) continue;
                uint16_t* dst = strip.ptr + dy * SCREEN_W + ox;
                for (uint16_t x = 0; x < hdr.width; ++x) {
                    dst[x] = next_src_pixel();
                }
            }
            flush_overlay_strip(fpga, strip.ptr, sy);
        }

        const uint32_t hold_ms = fe.hold_ms ? fe.hold_ms : default_ms;
        const int64_t frame_end = frame_t0 + static_cast<int64_t>(hold_ms) * 1000LL;
        while (esp_timer_get_time() < frame_end) {
            pump_audio();
            if (cbs.poll_dock) cbs.poll_dock();
            if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
            vTaskDelay(pdMS_TO_TICKS(8));
        }
    }

    // If audio is still playing after the last frame, hold cleanly until done or skipped (max 2.5 s)
    if (!skip && (use_embedded_aud || use_wav_aud)) {
        const int64_t tail_end = esp_timer_get_time() + 2'500'000LL;
        while (!skip && esp_timer_get_time() < tail_end) {
            pump_audio();
            const bool more_data = (use_embedded_aud && emb_rem >= 4) || (use_wav_aud && !wav.eof());
            if (!more_data && pcm.fifo_level_words() == 0) break;
            if (cbs.poll_dock) cbs.poll_dock();
            if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    pcm.stop(!skip);
    return true;
}

// ============================================================================
// Static / Multi-PNG Custom Boot Screen Player (PagedInflater -> GBAR -> Strip)
// ============================================================================
bool stream_gbar_frame(const std::string& raw_path,
                       hal::FpgaBus& fpga,
                       uint16_t* strip,
                       uint16_t bg_col,
                       int gain256) {
    core::ScopedFile f(std::fopen(raw_path.c_str(), "rb"));
    if (!f) return false;
    struct { char magic[4]; uint16_t w; uint16_t h; } hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, f.get()) != 1 ||
        std::memcmp(hdr.magic, "GBAR", 4) != 0 ||
        hdr.w == 0 || hdr.w > SCREEN_W || hdr.h == 0 || hdr.h > SCREEN_H) {
        return false;
    }

    const int ox = (SCREEN_W - static_cast<int>(hdr.w)) / 2;
    const int oy = (SCREEN_H - static_cast<int>(hdr.h)) / 2;
    const uint16_t bg_scaled = scale_argb1555(bg_col, gain256);

    for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
        const int rows = std::min(STRIP_H, SCREEN_H - sy);
        std::fill(strip, strip + rows * SCREEN_W, bg_scaled);
        for (int dy = 0; dy < rows; ++dy) {
            const int y = sy + dy;
            if (y < oy || y >= oy + static_cast<int>(hdr.h)) continue;
            uint16_t* dst = strip + dy * SCREEN_W + ox;
            if (std::fread(dst, sizeof(uint16_t), hdr.w, f.get()) != hdr.w) break;
            if (gain256 < 256) {
                for (uint16_t x = 0; x < hdr.w; ++x) dst[x] = scale_argb1555(dst[x], gain256);
            } else {
                for (uint16_t x = 0; x < hdr.w; ++x) dst[x] |= 0x8000u;
            }
        }
        flush_overlay_strip(fpga, strip, sy);
    }
    return true;
}

bool play_png_sequence_or_static(const std::vector<std::string>& pngs,
                                 const std::string& wav_path,
                                 const BootDirConfig& cfg,
                                 hal::FpgaBus& fpga,
                                 hal::DacTlv320& dac,
                                 bool pcm_audio_ready,
                                 bool audio_muted,
                                 const BootPlayCallbacks& cbs) {
    if (pngs.empty()) return false;
    ::mkdir("/sdcard/.gemos", 0755);
    ::mkdir("/sdcard/.gemos/tmp", 0755);
    const std::string tmp_raw = "/sdcard/.gemos/tmp/_boot_frame.raw";

    StripBuf strip;
    if (!strip) return false;

    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    WavStreamer wav;
    bool has_wav = false;
    if (!wav_path.empty() && pcm_audio_ready && !audio_muted) {
        if (wav.open(wav_path) && pcm.start(wav.is_stereo(), wav.rate_bits(), 0xFF)) {
            has_wav = true;
        }
    }

    const int64_t t0_us = esp_timer_get_time();
    auto pump_wav = [&]() {
        if (!has_wav) return;
        const int64_t elapsed_ms = (esp_timer_get_time() - t0_us) / 1000LL;
        if (elapsed_ms >= cfg.audio_delay_ms) {
            wav.pump(pcm);
        }
    };

    bool skip = false;
    if (pngs.size() == 1) {
        // Static PNG splash: decode once, smooth fade-in -> hold -> fade-out while streaming WAV
        uint16_t ow = 0, oh = 0;
        bool oom = false;
        if (!net::decode_png_to_raw_paged(pngs[0].c_str(), tmp_raw.c_str(), SCREEN_W, SCREEN_H, ow, oh, oom)) {
            ESP_LOGW(TAG, "Failed decoding boot PNG: %s (oom=%d)", pngs[0].c_str(), oom ? 1 : 0);
            return false;
        }

        // Smooth 6-step fade-in (~180 ms)
        for (int step = 1; step <= 6 && !skip; ++step) {
            pump_wav();
            stream_gbar_frame(tmp_raw, fpga, strip.ptr, cfg.bg_color, (step * 256) / 6);
            if (cbs.poll_dock) cbs.poll_dock();
            if (cbs.poll_skip && cbs.poll_skip()) skip = true;
            vTaskDelay(pdMS_TO_TICKS(18));
        }

        const int64_t hold_end = esp_timer_get_time() + static_cast<int64_t>(cfg.duration_ms) * 1000LL;
        while (!skip && esp_timer_get_time() < hold_end) {
            pump_wav();
            if (cbs.poll_dock && cbs.poll_dock()) {
                stream_gbar_frame(tmp_raw, fpga, strip.ptr, cfg.bg_color, 256);
            }
            if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
            vTaskDelay(pdMS_TO_TICKS(12));
        }

        // Smooth 5-step fade-out (~150 ms)
        for (int step = 4; step >= 0 && !skip; --step) {
            pump_wav();
            stream_gbar_frame(tmp_raw, fpga, strip.ptr, cfg.bg_color, (step * 256) / 5);
            if (cbs.poll_skip && cbs.poll_skip()) skip = true;
            vTaskDelay(pdMS_TO_TICKS(18));
        }
    } else {
        // Multi-frame PNG sequence
        const uint32_t frame_ms = std::max<uint32_t>(33u, 1000u / std::max(1, cfg.fps));
        for (const auto& p : pngs) {
            if (skip) break;
            const int64_t ft0 = esp_timer_get_time();
            pump_wav();
            uint16_t ow = 0, oh = 0;
            bool oom = false;
            if (net::decode_png_to_raw_paged(p.c_str(), tmp_raw.c_str(), SCREEN_W, SCREEN_H, ow, oh, oom)) {
                stream_gbar_frame(tmp_raw, fpga, strip.ptr, cfg.bg_color, 256);
            }
            const int64_t fend = ft0 + static_cast<int64_t>(frame_ms) * 1000LL;
            while (esp_timer_get_time() < fend) {
                pump_wav();
                if (cbs.poll_dock) cbs.poll_dock();
                if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }

    std::remove(tmp_raw.c_str());
    pcm.stop(!skip);
    return true;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================
std::vector<BootScreenEntry> scan_boot_screens(bool create_dir_if_missing) {
    std::vector<BootScreenEntry> out;

    // 1. Always include the 3 built-in choices first
    {
        BootScreenEntry e{};
        e.id          = "default";
        e.name        = "Default (Theme)";
        e.kind        = BootScreenKind::BuiltinDefault;
        e.has_audio   = false;
        e.is_animated = true;
        out.push_back(std::move(e));
    }
    {
        BootScreenEntry e{};
        e.id          = "gemos_advance";
        e.name        = "GemOS Advance [Sample]";
        e.kind        = BootScreenKind::BuiltinAdvance;
        e.has_audio   = true;
        e.is_animated = true;
        out.push_back(std::move(e));
    }
    {
        BootScreenEntry e{};
        e.id          = "none";
        e.name        = "None (Fast Boot)";
        e.kind        = BootScreenKind::BuiltinNone;
        e.has_audio   = false;
        e.is_animated = false;
        out.push_back(std::move(e));
    }

    if (create_dir_if_missing && !dir_exists(kBootScreensDir)) {
        ::mkdir(kBootScreensDir, 0755);
    }

    DIR* dir = ::opendir(kBootScreensDir);
    if (!dir) return out;

    std::vector<BootScreenEntry> custom;
    while (struct dirent* de = ::readdir(dir)) {
        const char* dn = de->d_name;
        if (!dn || dn[0] == '.') continue;
        const std::string entry_name(dn);
        const std::string full = std::string(kBootScreensDir) + "/" + entry_name;

        struct stat st{};
        if (::stat(full.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            // Check for boot.gbs or any .png inside folder
            const std::string gbs = full + "/boot.gbs";
            const std::string wav = full + "/boot.wav";
            const bool has_gbs = file_exists(gbs);
            bool has_png = false;
            int  png_cnt = 0;
            if (!has_gbs) {
                DIR* sub = ::opendir(full.c_str());
                if (sub) {
                    while (struct dirent* sde = ::readdir(sub)) {
                        if (sde->d_name[0] != '.' && ends_with_ci(sde->d_name, ".png")) {
                            has_png = true;
                            ++png_cnt;
                        }
                    }
                    ::closedir(sub);
                }
            }
            if (!has_gbs && !has_png) continue;

            BootDirConfig cfg{};
            parse_boot_cfg(full + "/boot.cfg", cfg);

            BootScreenEntry e{};
            e.id   = "sd:" + entry_name;
            e.name = cfg.name.empty() ? prettify_name(entry_name) : cfg.name;
            e.path = full;
            e.kind = BootScreenKind::CustomDir;
            if (file_exists(wav)) {
                e.audio_path = wav;
                e.has_audio  = true;
            }
            if (has_gbs) {
                GbsHeader gh{};
                if (read_gbs_header(gbs, gh)) {
                    if (cfg.name.empty() && gh.title[0] != '\0') {
                        e.name = std::string(gh.title, strnlen(gh.title, sizeof(gh.title)));
                    }
                    if (gh.audio_flags & 1u) e.has_audio = true;
                    e.is_animated = gh.frame_count > 1;
                }
            } else {
                e.is_animated = (png_cnt > 1);
            }
            custom.push_back(std::move(e));
        } else if (S_ISREG(st.st_mode)) {
            if (ends_with_ci(entry_name, ".gbs")) {
                GbsHeader gh{};
                if (!read_gbs_header(full, gh)) continue;
                BootScreenEntry e{};
                e.id   = "sd:" + entry_name;
                e.name = (gh.title[0] != '\0')
                             ? std::string(gh.title, strnlen(gh.title, sizeof(gh.title)))
                             : prettify_name(strip_ext(entry_name));
                e.path = full;
                e.kind = BootScreenKind::CustomGbs;
                e.has_audio   = (gh.audio_flags & 1u) != 0;
                e.is_animated = (gh.frame_count > 1);
                const std::string sidecar_wav = std::string(kBootScreensDir) + "/" + strip_ext(entry_name) + ".wav";
                if (!e.has_audio && file_exists(sidecar_wav)) {
                    e.audio_path = sidecar_wav;
                    e.has_audio  = true;
                }
                custom.push_back(std::move(e));
            } else if (ends_with_ci(entry_name, ".png")) {
                BootScreenEntry e{};
                e.id   = "sd:" + entry_name;
                e.name = prettify_name(strip_ext(entry_name));
                e.path = full;
                e.kind = BootScreenKind::CustomPng;
                e.is_animated = false;
                const std::string sidecar_wav = std::string(kBootScreensDir) + "/" + strip_ext(entry_name) + ".wav";
                if (file_exists(sidecar_wav)) {
                    e.audio_path = sidecar_wav;
                    e.has_audio  = true;
                }
                custom.push_back(std::move(e));
            }
        }
    }
    ::closedir(dir);

    std::sort(custom.begin(), custom.end(), [](const BootScreenEntry& a, const BootScreenEntry& b) {
        return to_lower_copy(a.name) < to_lower_copy(b.name);
    });
    for (auto& e : custom) out.push_back(std::move(e));
    return out;
}

BootScreenEntry resolve_boot_screen(const std::string& id,
                                    const std::vector<BootScreenEntry>& entries) {
    for (const auto& e : entries) {
        if (e.id == id) return e;
    }
    if (!entries.empty()) return entries.front();
    BootScreenEntry def{};
    def.id   = "default";
    def.name = "Default (Theme)";
    def.kind = BootScreenKind::BuiltinDefault;
    return def;
}

bool play_boot_screen(const BootScreenEntry& entry,
                      hal::FpgaBus& fpga,
                      hal::DacTlv320& dac,
                      bool pcm_audio_ready,
                      bool audio_muted,
                      const BootPlayCallbacks& cbs) {
    switch (entry.kind) {
        case BootScreenKind::BuiltinDefault:
        case BootScreenKind::BuiltinNone:
            return false;

        case BootScreenKind::BuiltinAdvance:
            play_gemos_advance(fpga, dac, pcm_audio_ready, audio_muted, cbs);
            return true;

        case BootScreenKind::CustomGbs:
            return play_gbs_file(entry.path, entry.audio_path, fpga, dac, pcm_audio_ready, audio_muted, cbs);

        case BootScreenKind::CustomPng: {
            BootDirConfig cfg{};
            return play_png_sequence_or_static({entry.path}, entry.audio_path, cfg,
                                               fpga, dac, pcm_audio_ready, audio_muted, cbs);
        }

        case BootScreenKind::CustomDir: {
            const std::string gbs = entry.path + "/boot.gbs";
            if (file_exists(gbs)) {
                return play_gbs_file(gbs, entry.audio_path, fpga, dac, pcm_audio_ready, audio_muted, cbs);
            }
            BootDirConfig cfg{};
            parse_boot_cfg(entry.path + "/boot.cfg", cfg);

            std::vector<std::string> pngs;
            if (file_exists(entry.path + "/splash.png")) {
                pngs.push_back(entry.path + "/splash.png");
            } else if (file_exists(entry.path + "/boot.png")) {
                pngs.push_back(entry.path + "/boot.png");
            } else {
                DIR* sub = ::opendir(entry.path.c_str());
                if (sub) {
                    while (struct dirent* sde = ::readdir(sub)) {
                        if (sde->d_name[0] != '.' && ends_with_ci(sde->d_name, ".png")) {
                            pngs.push_back(entry.path + "/" + sde->d_name);
                        }
                    }
                    ::closedir(sub);
                }
                std::sort(pngs.begin(), pngs.end());
            }
            return play_png_sequence_or_static(pngs, entry.audio_path, cfg,
                                               fpga, dac, pcm_audio_ready, audio_muted, cbs);
        }
    }
    return false;
}

} // namespace gamebub::ui
