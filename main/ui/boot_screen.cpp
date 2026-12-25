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
#include "ui/gba_boot_art.hpp"
#include "ui/retro_boot_art.hpp"

namespace gamebub::ui {

namespace {

constexpr const char* TAG = "boot_screen";
constexpr int SCREEN_W = 360;
constexpr int SCREEN_H = 240;
constexpr int STRIP_H  = 16;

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
        constexpr uint32_t kMaxChunkBytes = 64u * 1024u * 1024u;
        while (!got_data) {
            uint8_t ch[8]{};
            if (std::fread(ch, 1, 8, fp_) != 8) break;
            const uint32_t sz = rd32(ch + 4);
            if (sz > kMaxChunkBytes) break;
            if (std::memcmp(ch, "fmt ", 4) == 0 && sz >= 16) {
                uint8_t fmt[16]{};
                if (std::fread(fmt, 1, 16, fp_) != 16) break;
                const uint16_t audio_fmt = rd16(fmt + 0);
                channels_   = rd16(fmt + 2);
                src_rate_   = rd32(fmt + 4);
                bits_       = rd16(fmt + 14);
                if (sz > 16) {
                    const uint32_t rem = (sz - 16u) + (sz & 1u);
                    if (std::fseek(fp_, static_cast<long>(rem), SEEK_CUR) != 0) break;
                }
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
    void pump(PcmSession& pcm, uint32_t max_words = 3800) {
        if (eof_ || !fp_ || !pcm.active()) return;
        uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 128) return;
        const uint32_t target = std::min(free_w - 64u, max_words);

        uint32_t words[64];
        uint32_t pushed = 0;
        while (pushed < target && !eof_) {
            const uint32_t batch = std::min<uint32_t>(target - pushed, 64u);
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
        const int64_t frac = static_cast<int64_t>(phase_q16_);
        l = static_cast<int16_t>(prev_l_ + ((static_cast<int64_t>(curr_l_ - prev_l_) * frac) >> 16));
        r = static_cast<int16_t>(prev_r_ + ((static_cast<int64_t>(curr_r_ - prev_r_) * frac) >> 16));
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
// Built-in "GemOS Advance" Sample Boot
// Faithful Game Boy Advance startup: pure white screen, bold-italic royal-blue
// "GAME BUB" flying in letter-by-letter from bottom-right with rainbow sweep,
// diagonal sparkle, pink "By Gem OS" landing, and authentic F-major-over-Bb
// GBA arpeggio + crisp "ba-DING!" chime (pure integer LUT, 341 ms FIFO buffer).
// ============================================================================

// Quarter-wave sine LUT (64 entries -> full 256-step signed [-32767..+32767], zero float at runtime)
static constexpr int16_t kSinQ64[64] = {
       0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
    6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
   12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
   18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
   23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
   27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
   30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
   32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
};

inline int32_t fast_sin256(uint8_t ph) {
    const uint8_t q = (ph & 0x40u) ? static_cast<uint8_t>(63u - (ph & 0x3Fu)) : static_cast<uint8_t>(ph & 0x3Fu);
    const int32_t v = kSinQ64[q];
    return (ph & 0x80u) ? -v : v;
}

struct GbaVoice {
    uint32_t start_sample;
    uint32_t phase;
    uint32_t inc;       // Q24 phase increment @ 24,000 Hz: round(freq * 16777216 / 24000)
    int32_t  env;       // Q15 amplitude (0..32767)
    int32_t  peak;      // target peak Q15
    int32_t  atk_step;  // linear attack increment per sample
    int32_t  decay_q15; // multiplicative decay applied every 4 samples
    uint8_t  timbre;    // 0 = lush GBA organ/harp arpeggio, 1 = crisp GBA "ba-DING!" bell/chime
    bool     attacking;
    bool     active;
};

class GbaAudioSynth {
public:
    GbaAudioSynth() {
        // Real GBA BIOS startup chord: F major over Bb (Bbmaj13#11) rising harp-organ arpeggio
        // followed by the iconic high Game Boy Advance "ba-DING!" (C6 -> C7) when "By Gem OS" lands!
        struct NoteDef {
            uint32_t start_ms;
            uint32_t inc;
            int32_t  peak;
            int32_t  atk_step;
            int32_t  decay_q15;
            uint8_t  timbre;
        };
        // do_decay runs every 16 samples (1500 Hz): tau = 1 / (1500 * (32768 - decay_q15) / 32768)
        static constexpr NoteDef kNotes[kNumVoices] = {
            // Rising Bb-F-A-C-E-G-A-C ethereal organ/harp arpeggio (0.04s .. 0.64s)
            {   40,  162936u,  5400,  90, 32732, 0 }, // Bb3 (233.08 Hz) warm bass anchor (~0.61s)
            {  125,  244132u,  4800, 110, 32726, 0 }, // F4  (349.23 Hz)
            {  210,  307582u,  4600, 125, 32722, 0 }, // A4  (440.00 Hz)
            {  295,  365783u,  4400, 140, 32718, 0 }, // C5  (523.25 Hz)
            {  380,  460854u,  4200, 155, 32714, 0 }, // E5  (659.25 Hz)
            {  465,  548056u,  4000, 170, 32710, 0 }, // G5  (783.99 Hz)
            {  550,  615165u,  3900, 185, 32706, 0 }, // A5  (880.00 Hz)
            {  640,  731565u,  4200, 200, 32702, 0 }, // C6  (1046.50 Hz)
            // Iconic GBA landing "ba-DING!" synced to "By Gem OS" (1.08s -> 1.175s)
            { 1080,  731565u, 11000, 520, 32220, 1 }, // C6  (1046.50 Hz) crisp "ba-" pickup (~40ms)
            { 1175, 1463131u, 16500, 750, 32716, 1 }, // C7  (2093.00 Hz) sparkling "-DING!" (~1.2s tail)
            { 1175,  731565u,  8500, 520, 32724, 1 }, // C6  octave body under the ding
            { 1175, 1096112u,  4800, 420, 32700, 1 }, // G6  (1567.98 Hz) crystalline shimmer
        };
        for (int i = 0; i < kNumVoices; ++i) {
            v_[i].start_sample = kNotes[i].start_ms * 24u; // 24 samples/ms @ 24 kHz
            v_[i].phase        = 0;
            v_[i].inc          = kNotes[i].inc;
            v_[i].env          = 0;
            v_[i].peak         = kNotes[i].peak;
            v_[i].atk_step     = kNotes[i].atk_step;
            v_[i].decay_q15    = kNotes[i].decay_q15;
            v_[i].timbre       = kNotes[i].timbre;
            v_[i].attacking    = false;
            v_[i].active       = false;
        }
    }

    int16_t next_sample() {
        const uint32_t s = sample_idx_++;
        const bool do_decay = ((s & 15u) == 0u);
        int32_t acc = 0;

        for (int i = 0; i < kNumVoices; ++i) {
            auto& vc = v_[i];
            if (!vc.active && s == vc.start_sample) {
                vc.active    = true;
                vc.attacking = true;
                vc.env       = 0;
                vc.phase     = 0;
            }
            if (!vc.active) continue;

            if (vc.attacking) {
                vc.env += vc.atk_step;
                if (vc.env >= vc.peak) {
                    vc.env = vc.peak;
                    vc.attacking = false;
                }
            } else if (do_decay) {
                vc.env = (vc.env * vc.decay_q15) >> 15;
                if (vc.env < 4) {
                    vc.env = 0;
                    vc.active = false;
                    continue;
                }
            }

            const uint8_t p1 = static_cast<uint8_t>(vc.phase >> 16);
            int32_t w = 0;
            if (vc.timbre == 0) {
                // Lush organ/harp voice: fundamental + warm 2nd + soft 3rd harmonic
                w = fast_sin256(p1)
                  + (fast_sin256(static_cast<uint8_t>(p1 << 1)) >> 2)
                  + (fast_sin256(static_cast<uint8_t>(p1 * 3u)) >> 4);
                w = (w * 3) >> 2;
            } else {
                // Glossy GBA chime: pure sine bell + bright 2nd harmonic + gentle pulse edge on attack
                const int32_t s1 = fast_sin256(p1);
                const int32_t s2 = fast_sin256(static_cast<uint8_t>(p1 << 1));
                const int32_t sq = (p1 < 128u) ? 16384 : -16384;
                w = s1 + (s2 >> 2) + (sq >> 4);
                w = (w * 3) >> 2;
            }
            vc.phase += vc.inc;
            acc += (w * vc.env) >> 15;
        }

        // Gentle master fade-out at end (2.52s .. 2.72s) so tail reaches exact 0
        if (s > 60480u) {
            const int32_t rem = std::max<int32_t>(0, 65280 - static_cast<int32_t>(s));
            acc = (acc * rem) / 4800;
        }
        return static_cast<int16_t>(std::clamp<int32_t>(acc, -31500, 31500));
    }

    uint32_t sample_count() const { return sample_idx_; }

private:
    static constexpr int kNumVoices = 12;
    GbaVoice v_[kNumVoices]{};
    uint32_t sample_idx_{0};
};

const gba_art::AlphaMask4* find_gba_letter(char ch) {
    for (const auto& m : gba_art::kLetters) {
        if (m.ch == ch) return &m;
    }
    return nullptr;
}

inline uint8_t sample_mask4(const uint8_t* data, int w, int x, int y) {
    const int idx = y * w + x;
    const uint8_t b = data[idx >> 1];
    return (idx & 1) ? (b & 0x0Fu) : ((b >> 4) & 0x0Fu);
}

inline uint16_t blend_on_pixel(uint16_t dst_px, int r1, int g1, int b1, int a15) {
    if (a15 <= 0) return dst_px;
    if (a15 >= 15) return pack_rgb(r1, g1, b1);
    const int r0 = ((dst_px >> 10) & 0x1Fu) << 3;
    const int g0 = ((dst_px >>  5) & 0x1Fu) << 3;
    const int b0 = ((dst_px      ) & 0x1Fu) << 3;
    const int inv = 15 - a15;
    return pack_rgb((r0 * inv + r1 * a15) / 15,
                    (g0 * inv + g1 * a15) / 15,
                    (b0 * inv + b1 * a15) / 15);
}

void play_gemos_advance(hal::FpgaBus& fpga,
                        hal::DacTlv320& dac,
                        bool pcm_audio_ready,
                        bool audio_muted,
                        const BootPlayCallbacks& cbs) {
    StripBuf strip;
    if (!strip) return;

    // 24 kHz MONO packed (2 samples/word): 4096-word FIFO holds 341 ms of audio!
    // Combined with pure-integer LUT synth (<0.4 ms/refill) & mid-frame pumping -> 0 underruns.
    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    const bool audio_on = pcm.start(/*stereo=*/false, rev4::reg::pcm_audio::RATE_24K, 0xF4);
    GbaAudioSynth synth;
    constexpr uint32_t kTotalAudioSamples = 24000u * 276u / 100u; // 2.76 s (66,240 samples)

    auto pump_audio = [&]() {
        if (!audio_on || synth.sample_count() >= kTotalAudioSamples) return;
        const uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 256) return;
        const uint32_t rem_words = (kTotalAudioSamples - synth.sample_count() + 1u) / 2u;
        const uint32_t to_push = std::min<uint32_t>(free_w - 64u, rem_words);
        uint32_t buf[64];
        uint32_t done = 0;
        while (done < to_push) {
            const uint32_t n = std::min<uint32_t>(to_push - done, 64u);
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t s0 = synth.next_sample();
                const int16_t s1 = synth.next_sample();
                buf[i] = static_cast<uint16_t>(s0) | (static_cast<uint32_t>(static_cast<uint16_t>(s1)) << 16);
            }
            pcm.push_words(buf, n);
            done += n;
        }
        pcm.enable_playback();
    };

    // Precompute resting positions for "GAME BUB" (matches tools/gen_gba_boot_art.py)
    static constexpr const char* kWord = "GAME BUB";
    static constexpr int kWordLen = 8;
    const gba_art::AlphaMask4* masks[kWordLen]{};
    int rest_x[kWordLen]{};
    {
        int total_w = 0;
        for (int i = 0; i < kWordLen; ++i) {
            if (kWord[i] == ' ') {
                rest_x[i] = total_w;
                total_w += 16;
            } else {
                masks[i] = find_gba_letter(kWord[i]);
                rest_x[i] = total_w;
                total_w += (masks[i] ? (static_cast<int>(masks[i]->w) - 1) : 28);
            }
        }
        total_w += 1;
        const int x_start = (SCREEN_W - total_w) / 2;
        for (int i = 0; i < kWordLen; ++i) rest_x[i] += x_start;
    }

    // Authentic GBA rainbow palette cycled while each letter flies in from bottom-right
    static constexpr uint8_t kRainbow[6][3] = {
        { 252,  52,  68 }, // Red
        { 255, 152,  24 }, // Orange
        { 248, 212,  24 }, // Yellow
        {  38, 198,  92 }, // Green
        {  28, 184, 244 }, // Cyan
        { 232,  52, 186 }, // Magenta
    };
    static constexpr int kRoyalR = 30, kRoyalG = 38, kRoyalB = 144; // #1E2690 GBA Royal Blue
    static constexpr int kPinkR  = 234, kPinkG = 38, kPinkB  = 116; // #EA2674 GBA Pink-Magenta
    static constexpr int kLogoY  = 86;
    static constexpr int kSubY   = 150;
    static constexpr int kSubX   = (SCREEN_W - static_cast<int>(gba_art::kSubW)) / 2;

    // Pre-fill almost the entire 341 ms FPGA FIFO before frame 0 starts so audio + video lock cleanly!
    pump_audio();

    const int64_t t0_us = esp_timer_get_time();
    constexpr int kTotalMs = 2760;
    bool skip = false;

    while (!skip) {
        const int t_ms = static_cast<int>((esp_timer_get_time() - t0_us) / 1000LL);
        if (t_ms >= kTotalMs) break;

        pump_audio();
        if (cbs.poll_dock) cbs.poll_dock();
        if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }

        // Crisp pure white immediately (just like a real GBA!), smooth fade-to-black at 2.52s..2.76s
        int fade256 = 256;
        if (t_ms > 2520) {
            fade256 = std::clamp<int>(((kTotalMs - t_ms) * 256) / 240, 0, 256);
        }
        const uint16_t bg_px = scale_argb1555(0xFFFFu, fade256);

        // Compute per-letter flying arc state in pure integer Q8 math (0..256 progress)
        struct LetterPose {
            bool vis;
            int  x0, y0;
            int  dst_w, dst_h;
            int  inv_q8; // (src_dim << 8) / dst_dim
            int  r, g, b;
        } pose[kWordLen]{};

        int ord = 0;
        for (int i = 0; i < kWordLen; ++i) {
            if (!masks[i]) continue;
            const int32_t start_ms = 40 + ord * 76;
            const int32_t dur_ms   = 340;
            ++ord;
            const int32_t dt = t_ms - start_ms;
            if (dt < 0) {
                pose[i].vis = false;
                continue;
            }
            pose[i].vis = true;
            const int sw = masks[i]->w;
            const int sh = masks[i]->h;

            if (dt >= dur_ms) {
                // Landed cleanly in its resting GBA royal-blue slot
                pose[i].x0 = rest_x[i];
                pose[i].y0 = kLogoY;
                pose[i].dst_w = sw;
                pose[i].dst_h = sh;
                pose[i].inv_q8 = 256;
                pose[i].r = kRoyalR;
                pose[i].g = kRoyalG;
                pose[i].b = kRoyalB;
            } else {
                // Smooth ease-out progress u in [0..256]
                const int lin = (dt * 256) / dur_ms;
                const int inv_lin = 256 - lin;
                const int u = 256 - ((inv_lin * inv_lin) >> 8); // quadratic ease-out
                const int iu = 256 - u;

                // Quadratic Bezier arc from bottom-right (348, 224) curving high into (rest_x, kLogoY)
                const int sx = 348, sy_p = 224;
                const int cx = (sx + rest_x[i]) / 2 + 24;
                const int cy = 22;
                const int b0 = (iu * iu) >> 8;
                const int b1 = (2 * iu * u) >> 8;
                const int b2 = (u * u) >> 8;
                const int cur_x = (b0 * sx + b1 * cx + b2 * rest_x[i]) >> 8;
                const int cur_y = (b0 * sy_p + b1 * cy + b2 * kLogoY) >> 8;

                // Scale shrinks smoothly from 2.05x (525/256) -> 1.0x (256/256)
                const int scale_q8 = 256 + ((268 * iu) >> 8);
                const int dw = (sw * scale_q8) >> 8;
                const int dh = (sh * scale_q8) >> 8;
                pose[i].dst_w = std::max(1, dw);
                pose[i].dst_h = std::max(1, dh);
                pose[i].inv_q8 = (sw << 8) / pose[i].dst_w;
                pose[i].x0 = cur_x - (pose[i].dst_w - sw) / 2;
                pose[i].y0 = cur_y - (pose[i].dst_h - sh) / 2;

                // Vibrant rainbow color cycle while flying, blending to GBA royal blue on final 20%
                const int ci = ((dt / 42) + ord) % 6;
                const int rr = kRainbow[ci][0];
                const int rg = kRainbow[ci][1];
                const int rb = kRainbow[ci][2];
                if (lin < 200) {
                    pose[i].r = rr; pose[i].g = rg; pose[i].b = rb;
                } else {
                    const int k = ((lin - 200) * 256) / 56;
                    pose[i].r = rr + (((kRoyalR - rr) * k) >> 8);
                    pose[i].g = rg + (((kRoyalG - rg) * k) >> 8);
                    pose[i].b = rb + (((kRoyalB - rb) * k) >> 8);
                }
            }
        }

        // Diagonal sparkle & shine sweep across landed "GAME BUB" (0.82s .. 1.18s)
        const bool shine_on = (t_ms >= 820 && t_ms <= 1220);
        const int shine_x = 16 + ((t_ms - 820) * 336) / 360;

        // "By Gem OS" pops cleanly in GBA pink right at 1.08s (locked to "ba-DING!")
        const int sub_alpha15 = (t_ms < 1080) ? 0
                              : std::min(15, ((t_ms - 1080) * 15) / 85 + 1);

        // Star twinkle burst at top-right of GAME BUB right when chime hits (1.14s .. 1.46s)
        const bool star_on = (t_ms >= 1120 && t_ms <= 1480);
        int star_arm = 0;
        if (star_on) {
            const int sd = t_ms - 1120;
            star_arm = (sd < 90) ? ((sd * 13) / 90) : (((360 - sd) * 13) / 270);
        }

        // Render frame in 16-row strips (pure integer math -> ~6 ms full frame!)
        int strip_idx = 0;
        for (int sy = 0; sy < SCREEN_H; sy += STRIP_H, ++strip_idx) {
            if ((strip_idx & 3) == 2) pump_audio(); // Keep PCM FIFO topped up mid-frame!

            const int rows = std::min(STRIP_H, SCREEN_H - sy);
            std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, bg_px);

            // 1. Draw flying/landed "GAME BUB" letters from 4-bit anti-aliased masks
            for (int i = 0; i < kWordLen; ++i) {
                if (!pose[i].vis || !masks[i]) continue;
                const auto& lp = pose[i];
                const int y_lo = std::max(sy, lp.y0);
                const int y_hi = std::min(sy + rows, lp.y0 + lp.dst_h);
                if (y_lo >= y_hi) continue;

                const int x_lo = std::max(0, lp.x0);
                const int x_hi = std::min(SCREEN_W, lp.x0 + lp.dst_w);
                if (x_lo >= x_hi) continue;

                const int mw = masks[i]->w;
                const int mh = masks[i]->h;
                const uint8_t* mdata = masks[i]->data;
                const int inv_y_q8 = (mh << 8) / lp.dst_h;

                for (int y = y_lo; y < y_hi; ++y) {
                    const int src_y = std::min(mh - 1, ((y - lp.y0) * inv_y_q8) >> 8);
                    uint16_t* row_ptr = strip.ptr + (y - sy) * SCREEN_W;
                    const int shine_cx = shine_x - ((y - (kLogoY + 21)) >> 1);

                    for (int x = x_lo; x < x_hi; ++x) {
                        const int src_x = std::min(mw - 1, ((x - lp.x0) * lp.inv_q8) >> 8);
                        const uint8_t a = sample_mask4(mdata, mw, src_x, src_y);
                        if (a == 0) continue;

                        int r = lp.r, g = lp.g, b = lp.b;
                        if (shine_on) {
                            const int dist = std::abs(x - shine_cx);
                            if (dist < 22) {
                                const int boost = ((22 - dist) * 210) / 22;
                                r = std::min(255, r + boost);
                                g = std::min(255, g + boost);
                                b = std::min(255, b + (boost >> 1) + 90);
                            }
                        }
                        if (fade256 < 256) {
                            r = (r * fade256) >> 8;
                            g = (g * fade256) >> 8;
                            b = (b * fade256) >> 8;
                        }
                        row_ptr[x] = blend_on_pixel(row_ptr[x], r, g, b, a);
                    }
                }
            }

            // 2. Crisp gliding GBA twinkle star during sweep (y = kLogoY + 6)
            if (shine_on && shine_x >= 32 && shine_x <= 328) {
                const int sx = shine_x;
                const int sy_tw = kLogoY + 6;
                auto put_star = [&](int x, int y, int r, int g, int b) {
                    if (x < 0 || x >= SCREEN_W || y < sy || y >= sy + rows) return;
                    strip.ptr[(y - sy) * SCREEN_W + x] = scale_argb1555(pack_rgb(r, g, b), fade256);
                };
                for (int k = -7; k <= 7; ++k) {
                    put_star(sx + k, sy_tw, 120, 210, 255);
                    put_star(sx, sy_tw + k, 120, 210, 255);
                }
                for (int k = -3; k <= 3; ++k) {
                    put_star(sx + k, sy_tw, 255, 255, 255);
                    put_star(sx, sy_tw + k, 255, 255, 255);
                }
            }

            // 3. Peak GBA "bling!" 4-point sparkle burst at top-right of GAME BUB
            if (star_arm > 1) {
                const int sx = rest_x[kWordLen - 1] + (masks[kWordLen - 1] ? masks[kWordLen - 1]->w : 32) - 4;
                const int sy_st = kLogoY + 4;
                auto put_sp = [&](int x, int y, int r, int g, int b) {
                    if (x < 0 || x >= SCREEN_W || y < sy || y >= sy + rows) return;
                    strip.ptr[(y - sy) * SCREEN_W + x] = scale_argb1555(pack_rgb(r, g, b), fade256);
                };
                for (int k = -star_arm; k <= star_arm; ++k) {
                    put_sp(sx + k, sy_st, 255, 216, 64);
                    put_sp(sx, sy_st + k, 255, 216, 64);
                }
                const int da = star_arm / 2;
                for (int k = -da; k <= da; ++k) {
                    put_sp(sx + k, sy_st + k, 255, 240, 160);
                    put_sp(sx + k, sy_st - k, 255, 240, 160);
                }
                put_sp(sx, sy_st, 255, 255, 255);
            }

            // 4. "By Gem OS" in iconic GBA pink-magenta (#EA2674) right below GAME BUB
            if (sub_alpha15 > 0) {
                const int y_lo = std::max(sy, kSubY);
                const int y_hi = std::min(sy + rows, kSubY + static_cast<int>(gba_art::kSubH));
                for (int y = y_lo; y < y_hi; ++y) {
                    const int src_y = y - kSubY;
                    uint16_t* row_ptr = strip.ptr + (y - sy) * SCREEN_W;
                    const int r = (kPinkR * fade256) >> 8;
                    const int g = (kPinkG * fade256) >> 8;
                    const int b = (kPinkB * fade256) >> 8;
                    for (int x = 0; x < static_cast<int>(gba_art::kSubW); ++x) {
                        const uint8_t a = sample_mask4(gba_art::kSubData, gba_art::kSubW, x, src_y);
                        if (a == 0) continue;
                        const int eff_a = (a * sub_alpha15 + 7) / 15;
                        row_ptr[kSubX + x] = blend_on_pixel(row_ptr[kSubX + x], r, g, b, eff_a);
                    }
                }
            }

            flush_overlay_strip(fpga, strip.ptr, sy);
        }

        pump_audio();
        // Smooth ~60 FPS pacing without starving audio
        vTaskDelay(pdMS_TO_TICKS(6));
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

    std::unique_ptr<GbsFrameEntry[]> frames(new (std::nothrow) GbsFrameEntry[hdr.frame_count]);
    if (!frames ||
        std::fseek(vid_fp.get(), static_cast<long>(hdr.frame_table_offset), SEEK_SET) != 0 ||
        std::fread(frames.get(), sizeof(GbsFrameEntry), hdr.frame_count, vid_fp.get()) != hdr.frame_count) {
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
            const uint32_t want_w = std::min<uint32_t>({free_w - 64u, 3800u, emb_rem / 4u});
            uint32_t buf[64];
            uint32_t done = 0;
            while (done < want_w) {
                const uint32_t n = std::min<uint32_t>(want_w - done, 64u);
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
            if ((sy & 63) == 32) pump_audio();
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

    if (pngs.size() == 1) {
        // Static PNG splash: decode BEFORE allocating 13.5 KiB StripBuf + PcmSession DMA buffers!
        uint16_t ow = 0, oh = 0;
        bool oom = false;
        if (!net::decode_png_to_raw_paged(pngs[0].c_str(), tmp_raw.c_str(), SCREEN_W, SCREEN_H, ow, oh, oom)) {
            ESP_LOGW(TAG, "Failed decoding boot PNG: %s (oom=%d)", pngs[0].c_str(), oom ? 1 : 0);
            std::remove(tmp_raw.c_str());
            return false;
        }
    }

    StripBuf strip;
    if (!strip) {
        std::remove(tmp_raw.c_str());
        return false;
    }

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
    bool any_drawn = false;
    if (pngs.size() == 1) {
        any_drawn = true;
        // Smooth 6-step fade-in (~180 ms) while streaming WAV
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
                any_drawn = true;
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
    pcm.stop(!skip && any_drawn);
    return any_drawn;
}

// ============================================================================
// Built-in Demo #2: Mega Drive / Genesis ("GAME BUB!" spoken choir chant)
// ============================================================================
class ImaAdpcmDecoder {
public:
    ImaAdpcmDecoder(const uint8_t* data, uint32_t n_samples)
        : data_(data), total_(n_samples) {}

    bool done() const { return pos_ >= total_; }
    uint32_t remaining() const { return (pos_ < total_) ? (total_ - pos_) : 0u; }

    int16_t next_sample() {
        static constexpr int8_t kIdxTab[16] = {
            -1, -1, -1, -1, 2, 4, 6, 8,
            -1, -1, -1, -1, 2, 4, 6, 8,
        };
        static constexpr uint16_t kStepTab[89] = {
            7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
            34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
            157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
            724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
            3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
            15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
        };
        if (pos_ >= total_) return 0;
        const uint8_t b = data_[pos_ >> 1];
        const uint8_t code = (pos_ & 1u) ? ((b >> 4) & 0x0Fu) : (b & 0x0Fu);
        ++pos_;
        const int32_t step = kStepTab[idx_];
        int32_t delta = step >> 3;
        if (code & 4u) delta += step;
        if (code & 2u) delta += step >> 1;
        if (code & 1u) delta += step >> 2;
        pred_ = (code & 8u) ? (pred_ - delta) : (pred_ + delta);
        pred_ = std::clamp<int32_t>(pred_, -32768, 32767);
        idx_  = std::clamp<int>(idx_ + kIdxTab[code], 0, 88);
        return static_cast<int16_t>(pred_);
    }

private:
    const uint8_t* data_;
    uint32_t       total_;
    uint32_t       pos_{0};
    int32_t        pred_{0};
    int            idx_{0};
};

void play_gemos_sega(hal::FpgaBus& fpga,
                     hal::DacTlv320& dac,
                     bool pcm_audio_ready,
                     bool audio_muted,
                     const BootPlayCallbacks& cbs) {
    StripBuf strip;
    if (!strip) return;

    // 16 kHz mono packed (2 samples/word): 4096-word FIFO holds 512 ms of audio!
    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    const bool audio_on = pcm.start(/*stereo=*/false, rev4::reg::pcm_audio::RATE_16K, 0xFF);
    ImaAdpcmDecoder voice(retro_art::kSegaVoiceAdpcm, retro_art::kSegaVoiceSamples);
    bool voice_started = false;

    auto pump_voice = [&]() {
        if (!audio_on || !voice_started || voice.done()) return;
        const uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 192) return;
        const uint32_t rem_w = (voice.remaining() + 1u) / 2u;
        const uint32_t to_push = std::min<uint32_t>(free_w - 64u, rem_w);
        uint32_t buf[64];
        uint32_t done = 0;
        while (done < to_push) {
            const uint32_t n = std::min<uint32_t>(to_push - done, 64u);
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t s0 = voice.next_sample();
                const int16_t s1 = voice.next_sample();
                buf[i] = static_cast<uint16_t>(s0) | (static_cast<uint32_t>(static_cast<uint16_t>(s1)) << 16);
            }
            pcm.push_words(buf, n);
            done += n;
        }
        pcm.enable_playback();
    };

    const int ox = (SCREEN_W - static_cast<int>(retro_art::kSegaW)) / 2;
    const int oy = 88;
    const int sx = (SCREEN_W - static_cast<int>(retro_art::kSegaSubW)) / 2;
    const int sy_sub = 148;

    const int64_t t0_us = esp_timer_get_time();
    constexpr int kTotalMs = 2450;
    bool skip = false;

    while (!skip) {
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0_us) / 1000LL);
        if (elapsed_ms >= kTotalMs) break;

        // Kick off iconic 5-voice "GAAAAME — BUUUUB!" studio choir right as the Sonic-1 gleam finishes its sweep
        if (!voice_started && elapsed_ms >= 520) {
            voice_started = true;
        }
        pump_voice();

        // Crisp fade-in (0..180 ms), Sonic-1 horizontal cyan/white gleam (180..840 ms), hold, fade-out (2150..2450 ms)
        int master_g = 256;
        if (elapsed_ms < 180) master_g = (elapsed_ms * 256) / 180;
        else if (elapsed_ms > 2150) master_g = ((kTotalMs - elapsed_ms) * 256) / 300;
        master_g = std::clamp(master_g, 0, 256);

        // Classic Sonic-1 bright sky-blue/white shimmer wave sweeping briskly across the blue logo
        const int sheen_x = (elapsed_ms >= 180 && elapsed_ms <= 860)
                                ? (-56 + ((elapsed_ms - 180) * (static_cast<int>(retro_art::kSegaW) + 128)) / 680)
                                : -9999;
        const int sub_alpha = (elapsed_ms < 700) ? 0
                            : (elapsed_ms < 1020) ? ((elapsed_ms - 700) * 256) / 320
                            : 256;

        const uint16_t bg_px = scale_argb1555(pack_rgb(255, 255, 255), master_g);

        for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
            const int rows = std::min(STRIP_H, SCREEN_H - sy);
            std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, bg_px);

            for (int dy = 0; dy < rows; ++dy) {
                const int y = sy + dy;
                uint16_t* row = strip.ptr + dy * SCREEN_W;

                // Main double-lined Sega cobalt-blue "GAME BUB"
                if (y >= oy && y < oy + static_cast<int>(retro_art::kSegaH)) {
                    const int ly = y - oy;
                    const int grad = (ly * 256) / std::max<int>(1, retro_art::kSegaH - 1);
                    const int br0 = 0  + ((20 * grad) >> 8);
                    const int bg0 = 84 + ((68 * grad) >> 8);
                    const int bb0 = 186 + ((54 * grad) >> 8);
                    for (int lx = 0; lx < static_cast<int>(retro_art::kSegaW); ++lx) {
                        const uint8_t ao = sample_mask4(retro_art::kSegaOuter, retro_art::kSegaW, lx, ly);
                        if (ao == 0) continue;
                        const uint8_t ai = sample_mask4(retro_art::kSegaInner, retro_art::kSegaW, lx, ly);

                        int r = br0, g = bg0, b = bb0;
                        // Classic Sonic-1 icy-cyan/white shimmer sweep
                        const int dist = std::abs((lx - (ly >> 2)) - sheen_x);
                        if (dist < 28) {
                            const int hi = ((28 - dist) * 225) / 28;
                            r = std::min(255, r + (hi * 3) / 4);
                            g = std::min(255, g + hi);
                            b = std::min(255, b + (hi >> 1) + 40);
                        }
                        // Crisp white Sega inline channel inside the cobalt-blue walls
                        if (ai > 0) {
                            const int inv = 15 - ai;
                            r = (r * inv + 255 * ai) / 15;
                            g = (g * inv + 255 * ai) / 15;
                            b = (b * inv + 255 * ai) / 15;
                        }
                        const int inv_o = 15 - ao;
                        r = ((255 * inv_o + r * ao) / 15 * master_g) >> 8;
                        g = ((255 * inv_o + g * ao) / 15 * master_g) >> 8;
                        b = ((255 * inv_o + b * ao) / 15 * master_g) >> 8;
                        row[ox + lx] = pack_rgb(r, g, b);
                    }
                }

                // Subtitle "GEM OS • 16-BIT"
                if (sub_alpha > 0 && y >= sy_sub && y < sy_sub + static_cast<int>(retro_art::kSegaSubH)) {
                    const int ly = y - sy_sub;
                    for (int lx = 0; lx < static_cast<int>(retro_art::kSegaSubW); ++lx) {
                        const uint8_t a = sample_mask4(retro_art::kSegaSub, retro_art::kSegaSubW, lx, ly);
                        if (a == 0) continue;
                        const int eff = (a * sub_alpha) >> 8;
                        const int inv = 15 - eff;
                        const int r = ((255 * inv + 24 * eff) / 15 * master_g) >> 8;
                        const int g = ((255 * inv + 86 * eff) / 15 * master_g) >> 8;
                        const int b = ((255 * inv + 186 * eff) / 15 * master_g) >> 8;
                        row[sx + lx] = pack_rgb(r, g, b);
                    }
                }
            }

            flush_overlay_strip(fpga, strip.ptr, sy);
            if ((sy & 63) == 32) pump_voice();
        }

        if (cbs.poll_dock) cbs.poll_dock();
        if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
        vTaskDelay(pdMS_TO_TICKS(6));
    }

    pcm.stop(!skip);
}

// ============================================================================
// Built-in Demo #3: Game Boy Classic (DMG dot-matrix drop + "ba-DING!")
// ============================================================================
void play_gemos_dmg(hal::FpgaBus& fpga,
                    hal::DacTlv320& dac,
                    bool pcm_audio_ready,
                    bool audio_muted,
                    const BootPlayCallbacks& cbs) {
    StripBuf strip;
    if (!strip) return;

    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    const bool audio_on = pcm.start(/*stereo=*/false, rev4::reg::pcm_audio::RATE_24K, 0xEC);

    // Classic DMG 2-note square wave "ba-DING!" (B5 987.77 Hz -> B6 1975.53 Hz)
    uint32_t sample_idx = 0;
    uint32_t phase_q16  = 0;
    bool chime_started  = false;
    constexpr uint32_t kChimeSamples = 24000u * 95u / 100u; // 0.95 s
    // phase_inc = freq / 24000 * 65536
    constexpr uint32_t kIncB5 = 2697u; // 987.77 Hz
    constexpr uint32_t kIncB6 = 5395u; // 1975.53 Hz

    auto next_dmg_sample = [&]() -> int16_t {
        const uint32_t s = sample_idx++;
        if (s >= kChimeSamples) return 0;
        const bool note2 = (s >= 2520u); // 105 ms B5, then B6
        phase_q16 += note2 ? kIncB6 : kIncB5;
        const int32_t sq = (phase_q16 & 0x8000u) ? 1 : -1;
        int32_t env = 0;
        if (!note2) {
            env = 21000;
        } else {
            const uint32_t t = s - 2520u;
            // Crisp DMG hardware envelope decay (~15 steps over 845 ms)
            const int32_t rem = std::max<int32_t>(0, static_cast<int32_t>(kChimeSamples - 2520u) - static_cast<int32_t>(t));
            const int64_t frac = (static_cast<int64_t>(rem) * 256) / static_cast<int32_t>(kChimeSamples - 2520u);
            env = static_cast<int32_t>((22000LL * frac * frac) >> 16);
        }
        return static_cast<int16_t>(sq * env);
    };

    auto pump_chime = [&]() {
        if (!audio_on || !chime_started || sample_idx >= kChimeSamples) return;
        const uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 256) return;
        const uint32_t rem_w = (kChimeSamples - sample_idx + 1u) / 2u;
        const uint32_t to_push = std::min<uint32_t>(free_w - 64u, rem_w);
        uint32_t buf[64];
        uint32_t done = 0;
        while (done < to_push) {
            const uint32_t n = std::min<uint32_t>(to_push - done, 64u);
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t s0 = next_dmg_sample();
                const int16_t s1 = next_dmg_sample();
                buf[i] = static_cast<uint16_t>(s0) | (static_cast<uint32_t>(static_cast<uint16_t>(s1)) << 16);
            }
            pcm.push_words(buf, n);
            done += n;
        }
        pcm.enable_playback();
    };

    // Classic DMG 4-shade olive LCD palette
    const uint16_t c_bg_hi  = pack_rgb(155, 188, 15); // #9BBC0F LCD active background
    const uint16_t c_bg_grd = pack_rgb(143, 176, 15); // subtle dot-matrix grid line
    const uint16_t c_ink    = pack_rgb(15,  56,  15); // #0F380F crisp DMG dark pixel
    const uint16_t c_mid    = pack_rgb(48,  98,  48); // #306230 mid shadow

    const int ox = (SCREEN_W - static_cast<int>(retro_art::kDmgW)) / 2;
    constexpr int kRestY = 102;
    const int64_t t0_us = esp_timer_get_time();
    constexpr int kTotalMs = 2350;
    bool skip = false;

    while (!skip) {
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0_us) / 1000LL);
        if (elapsed_ms >= kTotalMs) break;

        // Smooth linear scroll down from top (0..1050 ms), snap to rest + trigger "ba-DING!"
        int logo_y = kRestY;
        if (elapsed_ms < 1050) {
            logo_y = -static_cast<int>(retro_art::kDmgH) +
                     ((elapsed_ms * (kRestY + static_cast<int>(retro_art::kDmgH))) / 1050);
        } else if (!chime_started) {
            chime_started = true;
        }
        pump_chime();

        int fade_g = 256;
        if (elapsed_ms > 2050) fade_g = ((kTotalMs - elapsed_ms) * 256) / 300;
        fade_g = std::clamp(fade_g, 0, 256);

        const uint16_t bg_p  = scale_argb1555(c_bg_hi, fade_g);
        const uint16_t grd_p = scale_argb1555(c_bg_grd, fade_g);
        const uint16_t ink_p = scale_argb1555(c_ink, fade_g);
        const uint16_t mid_p = scale_argb1555(c_mid, fade_g);

        for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
            const int rows = std::min(STRIP_H, SCREEN_H - sy);
            for (int dy = 0; dy < rows; ++dy) {
                const int y = sy + dy;
                uint16_t* row = strip.ptr + dy * SCREEN_W;
                const bool grid_row = ((y & 1) == 1);
                if (grid_row) {
                    std::fill(row, row + SCREEN_W, grd_p);
                } else {
                    for (int x = 0; x < SCREEN_W; ++x) {
                        row[x] = ((x & 1) == 1) ? grd_p : bg_p;
                    }
                }

                // Draw quantized dot-matrix "GAME BUB"
                if (y >= logo_y && y < logo_y + static_cast<int>(retro_art::kDmgH)) {
                    const int ly = y - logo_y;
                    for (int lx = 0; lx < static_cast<int>(retro_art::kDmgW); ++lx) {
                        const uint8_t a = sample_mask4(retro_art::kDmgLogo, retro_art::kDmgW, lx, ly);
                        if (a >= 8) {
                            row[ox + lx] = (grid_row || ((ox + lx) & 1)) ? mid_p : ink_p;
                        }
                    }
                }

                // Subtle "GEM OS" underline bar after landing
                if (elapsed_ms >= 1050 && y >= 136 && y <= 138) {
                    const int bx0 = (SCREEN_W - 140) / 2;
                    for (int x = bx0; x < bx0 + 140; ++x) {
                        row[x] = (y == 137) ? ink_p : mid_p;
                    }
                }
            }
            flush_overlay_strip(fpga, strip.ptr, sy);
            if ((sy & 63) == 32) pump_chime();
        }

        if (cbs.poll_dock) cbs.poll_dock();
        if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
        vTaskDelay(pdMS_TO_TICKS(12));
    }

    pcm.stop(!skip);
}

// ============================================================================
// Built-in Demo #4: PlayStation Prism (Authentic 2-Stage PS1 Startup + Audio)
//   Stage 1 (0.00s..2.05s): White SCE screen + scaling golden/orange/crimson
//                           3D split diamond + serif "GEM OS" & subtitle
//   Stage 2 (2.05s..4.20s): Black PS screen + 4-color 3D isometric "G" ribbon
//                           emblem + "GameBub" + "LICENSED BY GEM OS"
// ============================================================================
void play_gemos_psx(hal::FpgaBus& fpga,
                    hal::DacTlv320& dac,
                    bool pcm_audio_ready,
                    bool audio_muted,
                    const BootPlayCallbacks& cbs) {
    StripBuf strip;
    if (!strip) return;

    // 16 kHz mono packed (2 samples/word): 4096-word FIFO holds 512 ms of audio!
    PcmSession pcm(fpga, dac, pcm_audio_ready, audio_muted);
    const bool audio_on = pcm.start(/*stereo=*/false, rev4::reg::pcm_audio::RATE_16K, 0xF8);
    ImaAdpcmDecoder audio(retro_art::kPsxAudioAdpcm, retro_art::kPsxAudioSamples);

    auto pump_audio = [&]() {
        if (!audio_on || audio.done()) return;
        const uint32_t free_w = pcm.fifo_free_words();
        if (free_w < 192) return;
        const uint32_t rem_w = (audio.remaining() + 1u) / 2u;
        const uint32_t to_push = std::min<uint32_t>(free_w - 64u, rem_w);
        uint32_t buf[64];
        uint32_t done = 0;
        while (done < to_push) {
            const uint32_t n = std::min<uint32_t>(to_push - done, 64u);
            for (uint32_t i = 0; i < n; ++i) {
                const int16_t s0 = audio.next_sample();
                const int16_t s1 = audio.next_sample();
                buf[i] = static_cast<uint16_t>(s0) | (static_cast<uint32_t>(static_cast<uint16_t>(s1)) << 16);
            }
            pcm.push_words(buf, n);
            done += n;
        }
        pcm.enable_playback();
    };

    // Palettes for 4-bit indexed Part 1 diamond & Part 2 3D ribbon emblem
    static constexpr uint8_t kDiamondPal[5][3] = {
        {   0,   0,   0 }, // 0 = transparent
        { 245, 189,  24 }, // 1 = bright golden-yellow outer diamond
        { 229, 154,  20 }, // 2 = warm amber depth bevel
        { 236, 108,  24 }, // 3 = vivid orange-red upper-left triangle
        { 220,  42,  26 }, // 4 = rich crimson-red lower-right triangle
    };
    static constexpr uint8_t kEmblemPal[6][3] = {
        {   0,   0,   0 }, // 0 = transparent
        { 228,  28,  46 }, // 1 = crimson red front 3D 'G'
        { 158,  14,  30 }, // 2 = deep red 3D extrusion
        { 244, 198,  22 }, // 3 = bright gold-yellow floor ribbon
        {  18, 178, 138 }, // 4 = emerald green floor ribbon
        {  24, 118, 218 }, // 5 = cyan-blue floor ribbon
    };

    // Centered resting positions
    const int sce_top_x = (SCREEN_W - static_cast<int>(retro_art::kPsxSceTopW)) / 2;
    const int sce_top_y = 26;
    const int sce_bot_x = (SCREEN_W - static_cast<int>(retro_art::kPsxSceBotW)) / 2;
    const int sce_bot_y = 194;

    const int word_x = (SCREEN_W - static_cast<int>(retro_art::kPsxWordW)) / 2;
    const int word_y = 148;
    const int sub_x  = (SCREEN_W - static_cast<int>(retro_art::kPsxSubW)) / 2;
    const int sub_y  = 194;

    // Helper: cubic ease-out in Q8 [0..256]
    auto ease_out_q8 = [](int lin_q8) -> int {
        const int inv = 256 - std::clamp(lin_q8, 0, 256);
        const int inv2 = (inv * inv) >> 8;
        const int inv3 = (inv2 * inv) >> 8;
        return 256 - inv3;
    };

    // Pre-fill 512 ms FPGA PCM FIFO before frame 0 so audio + video stay locked!
    pump_audio();

    const int64_t t0_us = esp_timer_get_time();
    constexpr int kStageSplitMs = 2050;
    constexpr int kTotalMs      = 4200;
    bool skip = false;

    while (!skip) {
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0_us) / 1000LL);
        if (elapsed_ms >= kTotalMs) break;
        pump_audio();

        if (elapsed_ms < kStageSplitMs) {
            // ----------------------------------------------------------------
            // STAGE 1: Authentic White SCE Screen (0 .. 2050 ms)
            // ----------------------------------------------------------------
            int fade_q8 = 256;
            if (elapsed_ms < 320) {
                fade_q8 = (elapsed_ms * 256) / 320;
            } else if (elapsed_ms > 1700) {
                fade_q8 = std::clamp(((2010 - elapsed_ms) * 256) / 310, 0, 256);
            }
            fade_q8 = std::clamp(fade_q8, 0, 256);

            // Smooth cubic ease-out bloom of the 3D SCE diamond (0.64x -> 1.00x over 680 ms)
            const int bloom_u = (elapsed_ms < 680) ? ease_out_q8((elapsed_ms * 256) / 680) : 256;
            const int d_scale_q8 = 164 + ((92 * bloom_u) >> 8); // 164..256
            const int dst_w = std::max(1, (static_cast<int>(retro_art::kPsxDiamondW) * d_scale_q8) >> 8);
            const int dst_h = std::max(1, (static_cast<int>(retro_art::kPsxDiamondH) * d_scale_q8) >> 8);
            const int inv_x_q8 = (static_cast<int>(retro_art::kPsxDiamondW) << 8) / dst_w;
            const int inv_y_q8 = (static_cast<int>(retro_art::kPsxDiamondH) << 8) / dst_h;
            const int d_x0 = (SCREEN_W - dst_w) / 2;
            const int d_y0 = 118 - dst_h / 2;

            // Serif text fades in smoothly right after the diamond opens
            const int top_a = (elapsed_ms < 160) ? 0
                            : std::clamp(((elapsed_ms - 160) * 256) / 360, 0, 256);
            const int bot_a = (elapsed_ms < 300) ? 0
                            : std::clamp(((elapsed_ms - 300) * 256) / 380, 0, 256);

            const int bg_r = (244 * fade_q8) >> 8;
            const int bg_g = (244 * fade_q8) >> 8;
            const int bg_b = (240 * fade_q8) >> 8;
            const uint16_t bg_px = pack_rgb(bg_r, bg_g, bg_b);

            // Pre-scale diamond palette for this frame
            uint16_t d_pal[5]{};
            for (int i = 1; i < 5; ++i) {
                d_pal[i] = pack_rgb((kDiamondPal[i][0] * fade_q8) >> 8,
                                    (kDiamondPal[i][1] * fade_q8) >> 8,
                                    (kDiamondPal[i][2] * fade_q8) >> 8);
            }
            const int top_r = (20 * fade_q8) >> 8;
            const int top_g = (20 * fade_q8) >> 8;
            const int top_b = (26 * fade_q8) >> 8;
            const int bot_r = (40 * fade_q8) >> 8;
            const int bot_g = (40 * fade_q8) >> 8;
            const int bot_b = (48 * fade_q8) >> 8;

            for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
                const int rows = std::min(STRIP_H, SCREEN_H - sy);
                std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, bg_px);

                for (int dy = 0; dy < rows; ++dy) {
                    const int y = sy + dy;
                    uint16_t* row = strip.ptr + dy * SCREEN_W;

                    // 1. Serif "GEM OS" top header
                    if (top_a > 0 && y >= sce_top_y && y < sce_top_y + static_cast<int>(retro_art::kPsxSceTopH)) {
                        const int ly = y - sce_top_y;
                        for (int lx = 0; lx < static_cast<int>(retro_art::kPsxSceTopW); ++lx) {
                            const uint8_t a = sample_mask4(retro_art::kPsxSceTop, retro_art::kPsxSceTopW, lx, ly);
                            if (a == 0) continue;
                            const int eff = (a * top_a) >> 8;
                            if (eff > 0) row[sce_top_x + lx] = blend_on_pixel(row[sce_top_x + lx], top_r, top_g, top_b, eff);
                        }
                    }

                    // 2. Scaling golden/amber/orange/crimson 3D SCE diamond
                    if (y >= d_y0 && y < d_y0 + dst_h) {
                        const int src_y = std::min<int>(retro_art::kPsxDiamondH - 1, ((y - d_y0) * inv_y_q8) >> 8);
                        const int x_lo = std::max(0, d_x0);
                        const int x_hi = std::min(SCREEN_W, d_x0 + dst_w);
                        for (int x = x_lo; x < x_hi; ++x) {
                            const int src_x = std::min<int>(retro_art::kPsxDiamondW - 1, ((x - d_x0) * inv_x_q8) >> 8);
                            const uint8_t ci = sample_mask4(retro_art::kPsxDiamondIdx, retro_art::kPsxDiamondW, src_x, src_y);
                            if (ci >= 1 && ci <= 4) row[x] = d_pal[ci];
                        }
                    }

                    // 3. Serif "GAME BUB ENTERTAINMENT" bottom footer
                    if (bot_a > 0 && y >= sce_bot_y && y < sce_bot_y + static_cast<int>(retro_art::kPsxSceBotH)) {
                        const int ly = y - sce_bot_y;
                        for (int lx = 0; lx < static_cast<int>(retro_art::kPsxSceBotW); ++lx) {
                            const uint8_t a = sample_mask4(retro_art::kPsxSceBot, retro_art::kPsxSceBotW, lx, ly);
                            if (a == 0) continue;
                            const int eff = (a * bot_a) >> 8;
                            if (eff > 0) row[sce_bot_x + lx] = blend_on_pixel(row[sce_bot_x + lx], bot_r, bot_g, bot_b, eff);
                        }
                    }
                }

                flush_overlay_strip(fpga, strip.ptr, sy);
                if ((sy & 63) == 32) pump_audio();
            }
        } else {
            // ----------------------------------------------------------------
            // STAGE 2: Iconic Black PlayStation Screen (2050 .. 4200 ms)
            // ----------------------------------------------------------------
            const int s2_ms = elapsed_ms - kStageSplitMs;
            int fade_q8 = 256;
            if (s2_ms < 60) {
                fade_q8 = 0; // Crisp authentic PS1 black breath before emblem reveal
            } else if (s2_ms < 440) {
                fade_q8 = ((s2_ms - 60) * 256) / 380;
            } else if (elapsed_ms > 3800) {
                fade_q8 = std::clamp(((kTotalMs - elapsed_ms) * 256) / 400, 0, 256);
            }
            fade_q8 = std::clamp(fade_q8, 0, 256);

            // Silky cubic ease-out micro-scale (0.90x -> 1.00x) & gentle rise (+6px -> 0) on reveal
            const int rev_u = (s2_ms <= 60) ? 0
                            : (s2_ms < 580) ? ease_out_q8(((s2_ms - 60) * 256) / 520)
                            : 256;
            const int e_scale_q8 = 230 + ((26 * rev_u) >> 8);
            const int dst_w = std::max(1, (static_cast<int>(retro_art::kPsxEmblemW) * e_scale_q8) >> 8);
            const int dst_h = std::max(1, (static_cast<int>(retro_art::kPsxEmblemH) * e_scale_q8) >> 8);
            const int inv_x_q8 = (static_cast<int>(retro_art::kPsxEmblemW) << 8) / dst_w;
            const int inv_y_q8 = (static_cast<int>(retro_art::kPsxEmblemH) << 8) / dst_h;
            const int rise_px = ((256 - rev_u) * 6) >> 8;
            const int e_x0 = (SCREEN_W - dst_w) / 2;
            const int e_y0 = 42 + ((static_cast<int>(retro_art::kPsxEmblemH) - dst_h) / 2) + rise_px;

            // Gentle crystalline shimmer sweep across the emblem while chimes cascade (420..1180 ms into stage 2)
            const bool sheen_on = (s2_ms >= 420 && s2_ms <= 1180);
            const int sheen_x = (e_x0 - 28) + (((s2_ms - 420) * (dst_w + 56)) / 760);

            // Staggered typography reveal
            const int word_a = (s2_ms < 160) ? 0
                             : std::clamp(((s2_ms - 160) * 256) / 340, 0, 256);
            const int sub_a  = (s2_ms < 360) ? 0
                             : std::clamp(((s2_ms - 360) * 256) / 360, 0, 256);

            const uint16_t bg_px = pack_rgb((4 * fade_q8) >> 8, (4 * fade_q8) >> 8, (8 * fade_q8) >> 8);
            const int wr = (244 * fade_q8) >> 8;
            const int wg = (246 * fade_q8) >> 8;
            const int wb = (252 * fade_q8) >> 8;
            const int sr_c = (168 * fade_q8) >> 8;
            const int sg_c = (174 * fade_q8) >> 8;
            const int sb_c = (190 * fade_q8) >> 8;

            for (int sy = 0; sy < SCREEN_H; sy += STRIP_H) {
                const int rows = std::min(STRIP_H, SCREEN_H - sy);
                std::fill(strip.ptr, strip.ptr + rows * SCREEN_W, bg_px);

                if (fade_q8 > 0) {
                    for (int dy = 0; dy < rows; ++dy) {
                        const int y = sy + dy;
                        uint16_t* row = strip.ptr + dy * SCREEN_W;

                        // 1. 4-color 3D isometric "G" ribbon emblem
                        if (y >= e_y0 && y < e_y0 + dst_h) {
                            const int src_y = std::min<int>(retro_art::kPsxEmblemH - 1, ((y - e_y0) * inv_y_q8) >> 8);
                            const int x_lo = std::max(0, e_x0);
                            const int x_hi = std::min(SCREEN_W, e_x0 + dst_w);
                            const int sheen_cx = sheen_x - ((y - e_y0) >> 1);
                            for (int x = x_lo; x < x_hi; ++x) {
                                const int src_x = std::min<int>(retro_art::kPsxEmblemW - 1, ((x - e_x0) * inv_x_q8) >> 8);
                                const uint8_t ci = sample_mask4(retro_art::kPsxEmblemIdx, retro_art::kPsxEmblemW, src_x, src_y);
                                if (ci < 1 || ci > 5) continue;
                                int r = kEmblemPal[ci][0];
                                int g = kEmblemPal[ci][1];
                                int b = kEmblemPal[ci][2];
                                if (sheen_on) {
                                    const int dist = std::abs(x - sheen_cx);
                                    if (dist < 18) {
                                        const int boost = ((18 - dist) * 72) / 18;
                                        r = std::min(255, r + boost);
                                        g = std::min(255, g + boost);
                                        b = std::min(255, b + boost);
                                    }
                                }
                                row[x] = pack_rgb((r * fade_q8) >> 8, (g * fade_q8) >> 8, (b * fade_q8) >> 8);
                            }
                        }

                        // 2. Bold "GameBub" wordmark
                        if (word_a > 0 && y >= word_y && y < word_y + static_cast<int>(retro_art::kPsxWordH)) {
                            const int ly = y - word_y;
                            const int eff_scale = word_a;
                            for (int lx = 0; lx < static_cast<int>(retro_art::kPsxWordW); ++lx) {
                                const uint8_t a = sample_mask4(retro_art::kPsxWord, retro_art::kPsxWordW, lx, ly);
                                if (a == 0) continue;
                                const int eff = (a * eff_scale) >> 8;
                                if (eff > 0) row[word_x + lx] = blend_on_pixel(row[word_x + lx], wr, wg, wb, eff);
                            }
                        }

                        // 3. "LICENSED BY GEM OS" footer
                        if (sub_a > 0 && y >= sub_y && y < sub_y + static_cast<int>(retro_art::kPsxSubH)) {
                            const int ly = y - sub_y;
                            for (int lx = 0; lx < static_cast<int>(retro_art::kPsxSubW); ++lx) {
                                const uint8_t a = sample_mask4(retro_art::kPsxSub, retro_art::kPsxSubW, lx, ly);
                                if (a == 0) continue;
                                const int eff = (a * sub_a) >> 8;
                                if (eff > 0) row[sub_x + lx] = blend_on_pixel(row[sub_x + lx], sr_c, sg_c, sb_c, eff);
                            }
                        }
                    }
                }

                flush_overlay_strip(fpga, strip.ptr, sy);
                if ((sy & 63) == 32) pump_audio();
            }
        }

        if (cbs.poll_dock) cbs.poll_dock();
        if (cbs.poll_skip && cbs.poll_skip()) { skip = true; break; }
        vTaskDelay(pdMS_TO_TICKS(6));
    }

    pcm.stop(!skip);
}

} // namespace

// ============================================================================
// Public API
// ============================================================================
std::vector<BootScreenEntry> scan_boot_screens(bool create_dir_if_missing) {
    std::vector<BootScreenEntry> out;

    // 1. Always include built-in choices first (Default + 4 retro demos + Fast Boot)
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
        e.name        = "GemOS Advance (GBA)";
        e.kind        = BootScreenKind::BuiltinAdvance;
        e.has_audio   = true;
        e.is_animated = true;
        out.push_back(std::move(e));
    }
    {
        BootScreenEntry e{};
        e.id          = "gemos_sega";
        e.name        = "Mega Drive (Game Bub!)";
        e.kind        = BootScreenKind::BuiltinSega;
        e.has_audio   = true;
        e.is_animated = true;
        out.push_back(std::move(e));
    }
    {
        BootScreenEntry e{};
        e.id          = "gemos_dmg";
        e.name        = "Game Boy Classic";
        e.kind        = BootScreenKind::BuiltinDmg;
        e.has_audio   = true;
        e.is_animated = true;
        out.push_back(std::move(e));
    }
    {
        BootScreenEntry e{};
        e.id          = "gemos_psx";
        e.name        = "PlayStation Prism";
        e.kind        = BootScreenKind::BuiltinPsx;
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
            // Check for valid boot.gbs or any .png inside folder
            const std::string gbs = full + "/boot.gbs";
            const std::string wav = full + "/boot.wav";
            const bool has_gbs = file_exists(gbs);
            GbsHeader gh{};
            if (has_gbs && !read_gbs_header(gbs, gh)) {
                continue; // Skip corrupt/unrecognized boot.gbs folders consistently with standalone .gbs
            }
            bool has_png = false;
            bool has_single_named_png = false;
            int  png_cnt = 0;
            if (!has_gbs) {
                has_single_named_png = file_exists(full + "/splash.png") || file_exists(full + "/boot.png");
                if (has_single_named_png) {
                    has_png = true;
                    png_cnt = 1;
                } else {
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
                if (cfg.name.empty() && gh.title[0] != '\0') {
                    e.name = std::string(gh.title, strnlen(gh.title, sizeof(gh.title)));
                }
                if (gh.audio_flags & 1u) e.has_audio = true;
                e.is_animated = gh.frame_count > 1;
            } else {
                e.is_animated = !has_single_named_png && (png_cnt > 1);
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

        case BootScreenKind::BuiltinSega:
            play_gemos_sega(fpga, dac, pcm_audio_ready, audio_muted, cbs);
            return true;

        case BootScreenKind::BuiltinDmg:
            play_gemos_dmg(fpga, dac, pcm_audio_ready, audio_muted, cbs);
            return true;

        case BootScreenKind::BuiltinPsx:
            play_gemos_psx(fpga, dac, pcm_audio_ready, audio_muted, cbs);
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
