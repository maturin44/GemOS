#include "hal/uf2_flasher.hpp"
#include "hal/board_rev4.hpp"
#include "version.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_cpu.h>
#include <esp_flash.h>
#include <esp_flash_chips/esp_flash_types.h>
#include <esp_flash_chips/spi_flash_chip_driver.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_private/usb_phy.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <esp32s3/rom/cache.h>
#include <esp32s3/rom/rtc.h>
#include <freertos/task.h>
#include <hal/cpu_utility_ll.h>
#include <soc/gpio_reg.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/system_reg.h>
#include <soc/timer_group_reg.h>
#include <soc/usb_serial_jtag_reg.h>
#include <tinyusb.h>
#include <tinyusb_default_config.h>
#include <tusb.h>

namespace gamebub::hal {

namespace {

constexpr const char* TAG = "uf2_flasher";

// -----------------------------------------------------------------------------
// Virtual FAT16 Disk Geometry (31.25 MiB = 64,000 sectors x 512 B)
//   LBA 0        : Boot Sector / BPB (FAT16, 4 sectors/cluster = 15,959 clusters)
//   LBA 1..64    : FAT #1 (64 sectors = 16,384 entries)
//   LBA 65..128  : FAT #2 (64 sectors = 16,384 entries)
//   LBA 129..160 : Root Directory (512 entries x 32 B = 32 sectors)
//   LBA 161..164 : Cluster 2 -> INFO_UF2.TXT
//   LBA 165..168 : Cluster 3 -> INDEX.HTM
// -----------------------------------------------------------------------------
constexpr uint32_t DISK_SECTOR_SIZE       = 512u;
constexpr uint32_t DISK_TOTAL_SECTORS     = 64000u;
constexpr uint8_t  DISK_SECTORS_PER_CLUS  = 4u;
constexpr uint16_t DISK_RESERVED_SECTORS  = 1u;
constexpr uint8_t  DISK_NUM_FATS          = 2u;
constexpr uint16_t DISK_ROOT_ENTRIES      = 512u;
constexpr uint16_t DISK_SECTORS_PER_FAT   = 64u;
constexpr uint32_t DISK_ROOT_SECTORS      = (DISK_ROOT_ENTRIES * 32u) / DISK_SECTOR_SIZE; // 32
constexpr uint32_t DISK_FAT1_START_LBA    = DISK_RESERVED_SECTORS;                        // 1
constexpr uint32_t DISK_FAT2_START_LBA    = DISK_FAT1_START_LBA + DISK_SECTORS_PER_FAT;   // 65
constexpr uint32_t DISK_ROOT_START_LBA    = DISK_FAT2_START_LBA + DISK_SECTORS_PER_FAT;   // 129
constexpr uint32_t DISK_DATA_START_LBA    = DISK_ROOT_START_LBA + DISK_ROOT_SECTORS;      // 161
constexpr uint32_t DISK_INFO_UF2_LBA      = DISK_DATA_START_LBA;                          // Cluster 2
constexpr uint32_t DISK_INDEX_HTM_LBA     = DISK_DATA_START_LBA + DISK_SECTORS_PER_CLUS;  // Cluster 3

// FAT timestamp: 2026-01-01 00:00:00 -> ((2026-1980) << 9) | (1 << 5) | 1 = 0x5C21
constexpr uint16_t FAT_DEFAULT_DATE = 0x5C21u;
constexpr uint16_t FAT_DEFAULT_TIME = 0x0000u;

constexpr char kVolumeLabel[11] = { 'G','A','M','E',' ','B','U','B',' ',' ',' ' };

constexpr const char kInfoUf2Txt[] =
    "GEM OS UF2 Flasher v" GEM_OS_VERSION "\r\n"
    "Model: Game Bub Handheld\r\n"
    "Board-ID: Game_Bub-Handheld-4\r\n"
    "Hardware Version: 4\r\n";

constexpr const char kIndexHtm[] =
    "<!doctype html><html><head>"
    "<meta http-equiv=\"refresh\" content=\"0;URL='https://github.com/maturin44/GemOS'\"/>"
    "</head><body>Redirecting to <a href=\"https://github.com/maturin44/GemOS\">GEM OS</a></body></html>\r\n";

static_assert(sizeof(kInfoUf2Txt) - 1 <= DISK_SECTOR_SIZE, "INFO_UF2.TXT must fit in 1 sector");
static_assert(sizeof(kIndexHtm) - 1 <= DISK_SECTOR_SIZE, "INDEX.HTM must fit in 1 sector");

// UF2 protocol constants
constexpr uint32_t UF2_MAGIC_START0            = 0x0A324655u; // "UF2\n"
constexpr uint32_t UF2_MAGIC_START1            = 0x9E5D5157u;
constexpr uint32_t UF2_MAGIC_END               = 0x0AB16F30u;
constexpr uint32_t UF2_FLAG_NOT_MAIN_FLASH     = 0x00000001u;
constexpr uint32_t UF2_FLAG_FAMILY_ID_PRESENT  = 0x00002000u;
constexpr uint32_t UF2_FLAG_EXT_TAGS_PRESENT   = 0x00008000u;
constexpr uint32_t UF2_FAMILY_ESP32S3          = 0xC47E5767u;
constexpr uint32_t UF2_EXT_TAG_DEVICE_TYPE     = 0xC8A729u;

// ESP32-S3 application binary header constants
constexpr uint8_t  ESP_IMAGE_MAGIC             = 0xE9u;
constexpr uint16_t ESP_CHIP_ID_ESP32S3         = 0x0009u;
constexpr uint32_t ESP_APP_DESC_MAGIC          = 0xABCD5432u;

// Distinct USB descriptors so Windows never reuses cached SD MSC volume data
constexpr char kUsbLangId[] = { 0x09, 0x04 };
const char* kUf2StringDesc[] = {
    kUsbLangId,       // 0: English (0x0409)
    "Game Bub",       // 1: Manufacturer
    "Game Bub UF2",   // 2: Product
    "GEMOS-UF2-REV4", // 3: Serial (distinct from SD MSC)
    "GAME BUB UF2",   // 4: MSC Interface
};

const tusb_desc_device_t kUf2DeviceDesc = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = TINYUSB_ESPRESSIF_VID, // 0x303A
    .idProduct          = 0x40FE,                // Distinct from default MSC PID (0x4002)
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

inline uint16_t rd_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

inline void wr_le16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void wr_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void write_fat_dir_entry(uint8_t* dst, const char name11[11], uint8_t attr,
                         uint16_t first_cluster, uint32_t file_size) {
    std::memcpy(dst, name11, 11);
    dst[11] = attr;
    dst[12] = 0; // NTRes
    dst[13] = 0; // CrtTimeTenth
    wr_le16(dst + 14, FAT_DEFAULT_TIME);
    wr_le16(dst + 16, FAT_DEFAULT_DATE);
    wr_le16(dst + 18, FAT_DEFAULT_DATE);
    wr_le16(dst + 20, 0); // FstClusHI (0 for FAT16)
    wr_le16(dst + 22, FAT_DEFAULT_TIME);
    wr_le16(dst + 24, FAT_DEFAULT_DATE);
    wr_le16(dst + 26, first_cluster);
    wr_le32(dst + 28, file_size);
}

void synthesize_sector(uint32_t lba, uint8_t* out) {
    std::memset(out, 0, DISK_SECTOR_SIZE);

    if (lba == 0) {
        // FAT16 Boot Sector / BPB
        out[0] = 0xEB;
        out[1] = 0x3C;
        out[2] = 0x90;
        std::memcpy(out + 3, "UF2 UF2 ", 8);
        wr_le16(out + 11, DISK_SECTOR_SIZE);
        out[13] = DISK_SECTORS_PER_CLUS;
        wr_le16(out + 14, DISK_RESERVED_SECTORS);
        out[16] = DISK_NUM_FATS;
        wr_le16(out + 17, DISK_ROOT_ENTRIES);
        wr_le16(out + 19, static_cast<uint16_t>(DISK_TOTAL_SECTORS));
        out[21] = 0xF8; // Media descriptor
        wr_le16(out + 22, DISK_SECTORS_PER_FAT);
        wr_le16(out + 24, 32); // Sectors per track
        wr_le16(out + 26, 64); // Number of heads
        wr_le32(out + 28, 0);  // Hidden sectors
        wr_le32(out + 32, 0);  // TotSec32 (unused since TotSec16 != 0)
        out[36] = 0x80;        // Drive number
        out[37] = 0x00;        // Reserved1
        out[38] = 0x29;        // Extended boot signature
        wr_le32(out + 39, 0x47454D32u); // Volume serial ("GEM2")
        std::memcpy(out + 43, kVolumeLabel, 11);
        std::memcpy(out + 54, "FAT16   ", 8);
        out[510] = 0x55;
        out[511] = 0xAA;
    } else if (lba == DISK_FAT1_START_LBA || lba == DISK_FAT2_START_LBA) {
        // First sector of FAT1 / FAT2
        wr_le16(out + 0, 0xFFF8u); // Cluster 0: Media byte
        wr_le16(out + 2, 0xFFFFu); // Cluster 1: EOC / clean volume
        wr_le16(out + 4, 0xFFFFu); // Cluster 2: INFO_UF2.TXT (1 cluster)
        wr_le16(out + 6, 0xFFFFu); // Cluster 3: INDEX.HTM (1 cluster)
    } else if (lba == DISK_ROOT_START_LBA) {
        // Root directory: volume label + INFO_UF2.TXT + INDEX.HTM
        write_fat_dir_entry(out + 0,  kVolumeLabel,  0x08, 0, 0);
        write_fat_dir_entry(out + 32, "INFO_UF2TXT", 0x20, 2, static_cast<uint32_t>(sizeof(kInfoUf2Txt) - 1));
        write_fat_dir_entry(out + 64, "INDEX   HTM", 0x20, 3, static_cast<uint32_t>(sizeof(kIndexHtm) - 1));
    } else if (lba == DISK_INFO_UF2_LBA) {
        std::memcpy(out, kInfoUf2Txt, sizeof(kInfoUf2Txt) - 1);
    } else if (lba == DISK_INDEX_HTM_LBA) {
        std::memcpy(out, kIndexHtm, sizeof(kIndexHtm) - 1);
    }
}

// -----------------------------------------------------------------------------
// IRAM-Resident Commit Routine (Zero Flash / Rodata Dependencies)
// -----------------------------------------------------------------------------
IRAM_ATTR esp_err_t iram_flash_delay_us(void*, uint32_t us) {
    esp_rom_delay_us(us);
    return ESP_OK;
}

// Custom no-OS flash hook table placed strictly in DRAM.
// Only delay_us is needed by spi_flash_chip_generic_wait_idle; start/end are
// NULL because interrupts and caches are already disabled for the entire commit.
DRAM_ATTR const esp_flash_os_functions_t s_iram_noos_funcs = {
    .start               = nullptr,
    .end                 = nullptr,
    .region_protected    = nullptr,
    .delay_us            = &iram_flash_delay_us,
    .get_temp_buffer     = nullptr,
    .release_temp_buffer = nullptr,
    .check_yield         = nullptr,
    .yield               = nullptr,
    .get_system_time     = nullptr,
    .set_flash_op_status = nullptr,
};

IRAM_ATTR __attribute__((always_inline)) inline uint32_t fnv1a_32_words(const uint32_t* words, uint32_t word_count) {
    uint32_t h = 2166136261u;
    const auto* bytes = reinterpret_cast<const uint8_t*>(words);
    const uint32_t nbytes = word_count * 4u;
    for (uint32_t i = 0; i < nbytes; ++i) {
        h ^= bytes[i];
        h *= 16777619u;
    }
    return h;
}

IRAM_ATTR __attribute__((noinline)) [[noreturn]] void commit_staged_to_flash_and_reboot(
    esp_flash_t* chip,
    const uint8_t* sector_map,
    uint32_t num_blocks,
    uint32_t first_stage_addr,
    uint32_t expected_fnv1a,
    uint32_t* work_buf,
    uint32_t* verify_buf)
{
    constexpr uint32_t kTargetBase  = 0x100000u;
    constexpr uint32_t kStageBase   = 0x800000u;
    constexpr uint32_t kBlockSize   = 0x10000u; // 64 KiB
    constexpr uint32_t kChunkSize   = 4096u;    // 4 KiB
    constexpr uint32_t kChunkWords  = kChunkSize / 4u;
    constexpr uint32_t kWdtKey      = 0x50D83AA1u;
    constexpr uint32_t kLedBit      = (1u << (static_cast<uint32_t>(gamebub::rev4::PIN_LED) - 32u));

    // 1. Mask all interrupts on this core
    esp_cpu_intr_disable(0xFFFFFFFFu);

    // 2. Disable TIMERG0, TIMERG1, and RTC watchdogs via direct register writes
    REG_WRITE(TIMG_WDTWPROTECT_REG(0), kWdtKey);
    REG_WRITE(TIMG_WDTCONFIG0_REG(0), 0);
    REG_WRITE(TIMG_WDTWPROTECT_REG(0), 0);

    REG_WRITE(TIMG_WDTWPROTECT_REG(1), kWdtKey);
    REG_WRITE(TIMG_WDTCONFIG0_REG(1), 0);
    REG_WRITE(TIMG_WDTWPROTECT_REG(1), 0);

    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, kWdtKey);
    REG_WRITE(RTC_CNTL_WDTCONFIG0_REG, 0);
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, 0);

    // 3. Reset then stall the other core (matches esp_restart_noos order to avoid
    //    stalling mid-s32c1i and locking the memory arbiter)
    const uint32_t cur_core   = esp_cpu_get_core_id();
    const uint32_t other_core = (cur_core == 0u) ? 1u : 0u;
    esp_rom_software_reset_cpu(static_cast<int>(other_core));
    cpu_utility_ll_stall_cpu(other_core);

    // 4. Disable both instruction and data caches permanently until reset
    Cache_Disable_ICache();
    Cache_Disable_DCache();

    // 5. Switch the already-probed, timing-tuned ESP-IDF flash driver to our
    //    DRAM no-OS hook table and configure SPI1 host hardware.
    chip->os_func      = &s_iram_noos_funcs;
    chip->os_func_data = nullptr;
    chip->host->driver->dev_config(chip->host);

    const spi_flash_chip_t* drv = chip->chip_drv;

    // 6. Pre-flight verification: read back the first staged 4 KiB sector and confirm
    //    its FNV-1a hash matches before erasing a single byte of [0x100000, 0x800000).
    esp_err_t pre_err = drv->read(chip, work_buf, first_stage_addr, kChunkSize);
    uint32_t pre_hash = fnv1a_32_words(work_buf, kChunkWords);

    if (pre_err == ESP_OK && pre_hash == expected_fnv1a) {
        const bool can_block_erase = (drv->erase_block != nullptr && drv->block_erase_size == kBlockSize);
        bool led_on = true;

        for (uint32_t blk = 0; blk < num_blocks; ++blk) {
            if ((sector_map[blk >> 3] & (1u << (blk & 7u))) == 0u) {
                continue;
            }

            // Pulse purple LED on GPIO42 for visual progress during Phase 2 commit
            if (led_on) {
                REG_WRITE(GPIO_OUT1_W1TS_REG, kLedBit);
            } else {
                REG_WRITE(GPIO_OUT1_W1TC_REG, kLedBit);
            }
            led_on = !led_on;

            const uint32_t dst_blk = kTargetBase + blk * kBlockSize;
            const uint32_t src_blk = kStageBase  + blk * kBlockSize;

            // Up to 2 full erase+program+verify passes per 64 KiB block
            for (uint32_t attempt = 0; attempt < 2u; ++attempt) {
                bool blk_ok = true;

                if (can_block_erase) {
                    if (drv->erase_block(chip, dst_blk) != ESP_OK) {
                        blk_ok = false;
                    }
                } else {
                    for (uint32_t s = 0; s < kBlockSize && blk_ok; s += kChunkSize) {
                        if (drv->erase_sector(chip, dst_blk + s) != ESP_OK) {
                            blk_ok = false;
                        }
                    }
                }

                for (uint32_t sub = 0; sub < kBlockSize && blk_ok; sub += kChunkSize) {
                    if (drv->read(chip, work_buf, src_blk + sub, kChunkSize) != ESP_OK) {
                        blk_ok = false;
                        break;
                    }

                    // Skip programming all-0xFF sectors (already erased)
                    bool all_ff = true;
                    for (uint32_t w = 0; w < kChunkWords; ++w) {
                        if (work_buf[w] != 0xFFFFFFFFu) {
                            all_ff = false;
                            break;
                        }
                    }
                    if (all_ff) {
                        continue;
                    }

                    if (drv->write(chip, work_buf, dst_blk + sub, kChunkSize) != ESP_OK) {
                        blk_ok = false;
                        break;
                    }

                    // Readback verification of every programmed 4 KiB page
                    if (drv->read(chip, verify_buf, dst_blk + sub, kChunkSize) != ESP_OK) {
                        blk_ok = false;
                        break;
                    }
                    for (uint32_t w = 0; w < kChunkWords; ++w) {
                        if (verify_buf[w] != work_buf[w]) {
                            blk_ok = false;
                            break;
                        }
                    }
                }

                if (blk_ok) {
                    break;
                }
            }
        }
    }

    // 7. Turn LED off and wait for flash chip to finish any trailing operation
    REG_WRITE(GPIO_OUT1_W1TC_REG, kLedBit);
    if (drv->wait_idle != nullptr) {
        drv->wait_idle(chip, 500000u);
    }

    // 8. Clear bootloader DFU hint and restore SPI flash GPIO matrix defaults
    REG_WRITE(RTC_RESET_CAUSE_REG, 0);
    REG_WRITE(SYSTEM_CORE_1_CONTROL_1_REG, 0);
    WRITE_PERI_REG(GPIO_FUNC0_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC1_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC2_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC3_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC4_IN_SEL_CFG_REG, 0x30);
    WRITE_PERI_REG(GPIO_FUNC5_IN_SEL_CFG_REG, 0x30);

    // 9. CRITICAL: Reset and unstall the other core BEFORE SW_SYS_RST so PRO CPU
    //    is never left stalled in RTC_CNTL across the digital core reset!
    esp_rom_software_reset_cpu(static_cast<int>(other_core));
    cpu_utility_ll_unstall_cpu(other_core);
    esp_rom_software_reset_system();

    while (true) {
    }
}

} // namespace

// -----------------------------------------------------------------------------
// Static BDL Callback Trampolines
// -----------------------------------------------------------------------------
esp_err_t Uf2Flasher::bdl_read(esp_blockdev_handle_t dev, uint8_t* dst, size_t dst_size,
                               uint64_t src_addr, size_t len) {
    if (!dev || !dev->ctx || !dst || dst_size < len) return ESP_ERR_INVALID_ARG;
    return static_cast<Uf2Flasher*>(dev->ctx)->handle_disk_read(dst, src_addr, len);
}

esp_err_t Uf2Flasher::bdl_write(esp_blockdev_handle_t dev, const uint8_t* src,
                                uint64_t dst_addr, size_t len) {
    if (!dev || !dev->ctx || !src) return ESP_ERR_INVALID_ARG;
    return static_cast<Uf2Flasher*>(dev->ctx)->handle_disk_write(src, dst_addr, len);
}

esp_err_t Uf2Flasher::bdl_sync(esp_blockdev_handle_t) {
    return ESP_OK;
}

esp_err_t Uf2Flasher::bdl_ioctl(esp_blockdev_handle_t, const uint8_t, void*) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t Uf2Flasher::bdl_release(esp_blockdev_handle_t) {
    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Public Lifecycle
// -----------------------------------------------------------------------------
void Uf2Flasher::set_error(const char* msg) {
    std::snprintf(error_msg_, sizeof(error_msg_), "%s", msg ? msg : "Unknown UF2 error");
    state_.store(State::Error, std::memory_order_release);
    ESP_LOGE(TAG, "UF2 error: %s", error_msg_);
}

void Uf2Flasher::clear_staging_state_locked() {
    if (block_map_) {
        std::memset(block_map_, 0, BLOCK_MAP_BYTES);
    }
    std::memset(sector_map_, 0, sizeof(sector_map_));
    error_msg_[0] = '\0';
    blocks_received_.store(0, std::memory_order_relaxed);
    total_blocks_.store(0, std::memory_order_relaxed);
    completed_us_.store(0, std::memory_order_relaxed);
    first_stage_addr_   = 0;
    first_sector_fnv1a_ = 0;
    state_.store(State::Waiting, std::memory_order_release);
}

esp_err_t Uf2Flasher::begin() {
    if (usb_active_) return ESP_OK;

    if (!mtx_) {
        mtx_ = xSemaphoreCreateMutex();
        if (!mtx_) return ESP_ERR_NO_MEM;
    }

    if (!block_map_) {
        block_map_ = static_cast<uint8_t*>(
            heap_caps_calloc(1, BLOCK_MAP_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!coalesce_buf_) {
        coalesce_buf_ = static_cast<uint8_t*>(
            heap_caps_calloc(1, COALESCE_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!block_map_ || !coalesce_buf_) {
        if (block_map_) { heap_caps_free(block_map_); block_map_ = nullptr; }
        if (coalesce_buf_) { heap_caps_free(coalesce_buf_); coalesce_buf_ = nullptr; }
        return ESP_ERR_NO_MEM;
    }

    // Configure GPIO42 purple status LED
    if (!led_configured_) {
        gpio_config_t led_cfg{};
        led_cfg.pin_bit_mask = (1ULL << gamebub::rev4::PIN_LED);
        led_cfg.mode         = GPIO_MODE_OUTPUT;
        led_cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
        led_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        led_cfg.intr_type    = GPIO_INTR_DISABLE;
        gpio_config(&led_cfg);
        gpio_set_level(gamebub::rev4::PIN_LED, 0);
        led_configured_ = true;
    }

    xSemaphoreTake(mtx_, portMAX_DELAY);
    clear_staging_state_locked();
    xSemaphoreGive(mtx_);

    // 1. Force a crisp electrical disconnect on USB Serial/JTAG D+ so the host OS
    //    tears down the COM port before USB OTG enumerates as the GAME BUB UF2 drive.
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN);
    vTaskDelay(pdMS_TO_TICKS(120));

    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG,
                USB_SERIAL_JTAG_USB_PAD_ENABLE |
                USB_SERIAL_JTAG_DP_PULLUP |
                USB_SERIAL_JTAG_DP_PULLDOWN |
                USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);

    // 2. Populate virtual block device descriptor (512 B sectors, no erase-before-write)
    static const esp_blockdev_ops_t s_ops = {
        .read    = &Uf2Flasher::bdl_read,
        .write   = &Uf2Flasher::bdl_write,
        .erase   = nullptr,
        .sync    = &Uf2Flasher::bdl_sync,
        .ioctl   = &Uf2Flasher::bdl_ioctl,
        .release = &Uf2Flasher::bdl_release,
    };

    std::memset(&blockdev_, 0, sizeof(blockdev_));
    blockdev_.ctx                            = this;
    blockdev_.device_flags.val               = 0;
    blockdev_.geometry.disk_size             = static_cast<uint64_t>(DISK_TOTAL_SECTORS) * DISK_SECTOR_SIZE;
    blockdev_.geometry.read_size             = DISK_SECTOR_SIZE;
    blockdev_.geometry.write_size            = DISK_SECTOR_SIZE;
    blockdev_.geometry.erase_size            = 0;
    blockdev_.geometry.recommended_read_size = COALESCE_BYTES;
    blockdev_.geometry.recommended_write_size = COALESCE_BYTES;
    blockdev_.ops                            = &s_ops;

    // 3. Install TinyUSB MSC driver with auto_mount_off=1 so TinyUSB NEVER attempts
    //    to mount our virtual UF2 block device onto local FatFs on detach/eject.
    tinyusb_msc_driver_config_t drv_cfg{};
    drv_cfg.user_flags.auto_mount_off = 1;
    esp_err_t err = tinyusb_msc_install_driver(&drv_cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "tinyusb_msc_install_driver failed: %s", esp_err_to_name(err));
        restore_usb_serial_jtag();
        return err;
    }

    // 4. Register our virtual FAT16 block device with TinyUSB MSC
    tinyusb_msc_storage_config_t storage_cfg{};
    storage_cfg.medium.blockdev = &blockdev_;
    storage_cfg.mount_point     = TINYUSB_MSC_STORAGE_MOUNT_USB;
    err = tinyusb_msc_new_storage_blockdev(&storage_cfg, &msc_hdl_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_msc_new_storage_blockdev failed: %s", esp_err_to_name(err));
        tinyusb_msc_uninstall_driver();
        restore_usb_serial_jtag();
        return err;
    }

    // 5. Install TinyUSB device stack pinned to Core 0 (UI runs on Core 1)
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    tusb_cfg.task.xCoreID                 = 0;
    tusb_cfg.task.priority                = 5;
    tusb_cfg.task.size                    = 4096;
    tusb_cfg.descriptor.device            = &kUf2DeviceDesc;
    tusb_cfg.descriptor.string            = kUf2StringDesc;
    tusb_cfg.descriptor.string_count      = static_cast<int>(sizeof(kUf2StringDesc) / sizeof(kUf2StringDesc[0]));
    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(err));
        tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
        tinyusb_msc_uninstall_driver();
        restore_usb_serial_jtag();
        return err;
    }

    usb_active_   = true;
    led_epoch_us_ = esp_timer_get_time();
    ESP_LOGI(TAG, "Hands-free UF2 Flash Mode active (GAME BUB drive mounted)");
    return ESP_OK;
}

void Uf2Flasher::reset_transfer() {
    if (!mtx_) return;
    xSemaphoreTake(mtx_, portMAX_DELAY);
    clear_staging_state_locked();
    xSemaphoreGive(mtx_);
}

void Uf2Flasher::stop_usb_only() {
    if (!usb_active_) return;

    // Pull USB D+ low first so host stops queuing WRITE10 transfers, then wait for
    // any active deferred write in TinyUSB task to drain cleanly before stopping task.
    tud_disconnect();
    for (int i = 0; i < 50 && in_write_.load(std::memory_order_acquire) != 0; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(80));

    tinyusb_driver_uninstall();

    if (msc_hdl_) {
        tinyusb_msc_delete_storage(msc_hdl_);
        msc_hdl_ = nullptr;
    }
    tinyusb_msc_uninstall_driver();
    usb_active_ = false;
}

void Uf2Flasher::restore_usb_serial_jtag() {
    usb_phy_config_t phy_conf = {};
    phy_conf.controller = USB_PHY_CTRL_SERIAL_JTAG;
    phy_conf.target     = USB_PHY_TARGET_INT;
    usb_phy_handle_t jtag_phy = nullptr;
    if (usb_new_phy(&phy_conf, &jtag_phy) == ESP_OK && jtag_phy) {
        usb_del_phy(jtag_phy);
    }

    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN);
    vTaskDelay(pdMS_TO_TICKS(120));
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLDOWN);
    REG_SET_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
    REG_CLR_BIT(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
}

void Uf2Flasher::cancel() {
    stop_usb_only();

    if (led_configured_) {
        gpio_set_level(gamebub::rev4::PIN_LED, 0);
    }

    if (block_map_)    { heap_caps_free(block_map_);    block_map_    = nullptr; }
    if (coalesce_buf_) { heap_caps_free(coalesce_buf_); coalesce_buf_ = nullptr; }
    if (commit_buf_)   { heap_caps_free(commit_buf_);   commit_buf_   = nullptr; }
    if (verify_buf_)   { heap_caps_free(verify_buf_);   verify_buf_   = nullptr; }

    state_.store(State::Idle, std::memory_order_release);
    restore_usb_serial_jtag();
    ESP_LOGI(TAG, "Exited UF2 Flash Mode cleanly");
}

void Uf2Flasher::update_led() {
    if (!led_configured_) return;
    State st = state_.load(std::memory_order_acquire);
    if (st == State::Idle) {
        gpio_set_level(gamebub::rev4::PIN_LED, 0);
        return;
    }

    int64_t elapsed_ms = (esp_timer_get_time() - led_epoch_us_) / 1000;
    if (st == State::Receiving || st == State::ReadyToCommit) {
        // Rapid 100ms pulse during active USB transfer
        gpio_set_level(gamebub::rev4::PIN_LED, ((elapsed_ms / 100) & 1) ? 1 : 0);
    } else if (st == State::Error) {
        // Solid ON on error
        gpio_set_level(gamebub::rev4::PIN_LED, 1);
    } else {
        // Match stock Game Bub DFU double-blink cadence:
        // 150ms ON, 150ms OFF, 150ms ON, 1000ms OFF (1450ms period)
        int64_t phase = elapsed_ms % 1450;
        bool on = (phase < 150) || (phase >= 300 && phase < 450);
        gpio_set_level(gamebub::rev4::PIN_LED, on ? 1 : 0);
    }
}

Uf2Flasher::Status Uf2Flasher::status() const {
    Status out{};
    out.state           = state_.load(std::memory_order_acquire);
    out.blocks_received = blocks_received_.load(std::memory_order_relaxed);
    out.total_blocks    = total_blocks_.load(std::memory_order_relaxed);
    out.completed_us    = completed_us_.load(std::memory_order_relaxed);
    if (mtx_) {
        xSemaphoreTake(mtx_, portMAX_DELAY);
        std::memcpy(out.error_msg, error_msg_, sizeof(out.error_msg));
        xSemaphoreGive(mtx_);
    }
    return out;
}

// -----------------------------------------------------------------------------
// Virtual FAT16 Read & UF2 Staging Write
// -----------------------------------------------------------------------------
esp_err_t Uf2Flasher::handle_disk_read(uint8_t* dst, uint64_t src_addr, size_t len) {
    if ((src_addr % DISK_SECTOR_SIZE) != 0 || (len % DISK_SECTOR_SIZE) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t lba = static_cast<uint32_t>(src_addr / DISK_SECTOR_SIZE);
    size_t count = len / DISK_SECTOR_SIZE;
    for (size_t i = 0; i < count; ++i) {
        synthesize_sector(lba + static_cast<uint32_t>(i), dst + i * DISK_SECTOR_SIZE);
    }
    return ESP_OK;
}

esp_err_t Uf2Flasher::flush_coalesced(uint32_t& run_stage_addr, uint32_t& run_len) {
    if (run_len == 0) return ESP_OK;
    esp_err_t err = esp_flash_write(nullptr, coalesce_buf_, run_stage_addr, run_len);
    run_len = 0;
    return err;
}

esp_err_t Uf2Flasher::handle_disk_write(const uint8_t* src, uint64_t dst_addr, size_t len) {
    (void)dst_addr;
    if ((len % DISK_SECTOR_SIZE) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    in_write_.fetch_add(1, std::memory_order_acq_rel);
    xSemaphoreTake(mtx_, portMAX_DELAY);

    uint32_t run_stage_addr = 0;
    uint32_t run_len        = 0;

    const size_t n_sectors = len / DISK_SECTOR_SIZE;
    for (size_t i = 0; i < n_sectors; ++i) {
        const uint8_t* blk = src + i * DISK_SECTOR_SIZE;

        // Ignore non-UF2 host metadata writes (FAT, RootDir, Spotlight, System Volume Info)
        if (rd_le32(blk + 0)   != UF2_MAGIC_START0 ||
            rd_le32(blk + 4)   != UF2_MAGIC_START1 ||
            rd_le32(blk + 508) != UF2_MAGIC_END) {
            continue;
        }

        State st = state_.load(std::memory_order_relaxed);
        if (st != State::Waiting && st != State::Receiving) {
            continue;
        }

        const uint32_t flags      = rd_le32(blk + 8);
        const uint32_t target_adr = rd_le32(blk + 12);
        const uint32_t payload_sz = rd_le32(blk + 16);
        const uint32_t block_no   = rd_le32(blk + 20);
        const uint32_t num_blocks = rd_le32(blk + 24);
        const uint32_t family_id  = rd_le32(blk + 28);

        if (flags & UF2_FLAG_NOT_MAIN_FLASH) {
            continue;
        }

        if ((flags & UF2_FLAG_FAMILY_ID_PRESENT) == 0u || family_id != UF2_FAMILY_ESP32S3) {
            set_error("Wrong device (not ESP32-S3 UF2)");
            break;
        }

        if (payload_sz != UF2_PAYLOAD_SIZE) {
            set_error("Unsupported UF2 block size");
            break;
        }

        // Validate Game Bub Rev 4 extension tag if present
        if (flags & UF2_FLAG_EXT_TAGS_PRESENT) {
            uint32_t off = 32u + payload_sz;
            bool hw_ok = true;
            while (off + 4u <= 508u) {
                uint8_t tlen = blk[off];
                if (tlen == 0) break;
                if (tlen < 4u || off + tlen > 508u) {
                    hw_ok = false;
                    break;
                }
                uint32_t tid = static_cast<uint32_t>(blk[off + 1])
                             | (static_cast<uint32_t>(blk[off + 2]) << 8)
                             | (static_cast<uint32_t>(blk[off + 3]) << 16);
                if (tid == UF2_EXT_TAG_DEVICE_TYPE) {
                    if (tlen < 12u ||
                        std::memcmp(blk + off + 4, "bub!", 4) != 0 ||
                        blk[off + 10] != 4u ||
                        blk[off + 11] != 1u) {
                        hw_ok = false;
                        break;
                    }
                }
                off += (static_cast<uint32_t>(tlen) + 3u) & ~3u;
            }
            if (!hw_ok) {
                set_error("Wrong Game Bub hardware rev");
                break;
            }
        }

        // Strictly protect [0x000000, 0x100000) (bootloader, partition table, NVS, stock DFU)
        // and prevent writing into staging area [0x800000, 0x1000000)
        if ((target_adr & 0xFFu) != 0u ||
            target_adr < TARGET_BASE ||
            target_adr > (TARGET_END - UF2_PAYLOAD_SIZE)) {
            set_error("Refused out-of-range flash addr");
            break;
        }

        if (num_blocks == 0u || num_blocks > MAX_UF2_BLOCKS || block_no >= num_blocks) {
            set_error("Invalid UF2 block count");
            break;
        }

        uint32_t expected_total = total_blocks_.load(std::memory_order_relaxed);
        if (expected_total == 0u) {
            total_blocks_.store(num_blocks, std::memory_order_relaxed);
            state_.store(State::Receiving, std::memory_order_release);
            ESP_LOGI(TAG, "Receiving UF2 transfer: %lu blocks", static_cast<unsigned long>(num_blocks));
        } else if (expected_total != num_blocks) {
            set_error("Conflicting UF2 transfer");
            break;
        }

        // Skip duplicate block writes (idempotent against OS re-writes)
        const uint32_t bm_idx  = block_no >> 3;
        const uint8_t  bm_mask = static_cast<uint8_t>(1u << (block_no & 7u));
        if ((block_map_[bm_idx] & bm_mask) != 0u) {
            continue;
        }

        const uint32_t rel_addr   = target_adr - TARGET_BASE;
        const uint32_t stage_addr = STAGE_BASE + rel_addr;
        const uint32_t blk64      = rel_addr >> 16;
        const uint32_t sm_idx     = blk64 >> 3;
        const uint8_t  sm_mask    = static_cast<uint8_t>(1u << (blk64 & 7u));

        // Lazily erase each touched 64 KiB staging block before writing to it
        if ((sector_map_[sm_idx] & sm_mask) == 0u) {
            esp_err_t ferr = flush_coalesced(run_stage_addr, run_len);
            if (ferr != ESP_OK) {
                set_error("Staging flash write failed");
                break;
            }
            const uint32_t erase_addr = STAGE_BASE + (blk64 << 16);
            ferr = esp_flash_erase_region(nullptr, erase_addr, ERASE_BLOCK_SIZE);
            if (ferr != ESP_OK) {
                set_error("Staging flash erase failed");
                break;
            }
            sector_map_[sm_idx] |= sm_mask;
        }

        // Coalesce consecutive 256 B payloads within this USB transfer (up to 4 KiB)
        if (run_len > 0u &&
            (run_stage_addr + run_len != stage_addr || run_len + UF2_PAYLOAD_SIZE > COALESCE_BYTES)) {
            esp_err_t ferr = flush_coalesced(run_stage_addr, run_len);
            if (ferr != ESP_OK) {
                set_error("Staging flash write failed");
                break;
            }
        }
        if (run_len == 0u) {
            run_stage_addr = stage_addr;
        }
        std::memcpy(coalesce_buf_ + run_len, blk + 32, UF2_PAYLOAD_SIZE);
        run_len += UF2_PAYLOAD_SIZE;

        block_map_[bm_idx] |= bm_mask;
        uint32_t rx = blocks_received_.fetch_add(1, std::memory_order_relaxed) + 1u;
        if (rx >= num_blocks) {
            esp_err_t ferr = flush_coalesced(run_stage_addr, run_len);
            if (ferr != ESP_OK) {
                set_error("Final staging write failed");
                break;
            }
            completed_us_.store(esp_timer_get_time(), std::memory_order_relaxed);
            state_.store(State::ReadyToCommit, std::memory_order_release);
            ESP_LOGI(TAG, "UF2 staging complete (%lu/%lu blocks)",
                     static_cast<unsigned long>(rx), static_cast<unsigned long>(num_blocks));
        }
    }

    if (run_len > 0u && state_.load(std::memory_order_relaxed) != State::Error) {
        if (flush_coalesced(run_stage_addr, run_len) != ESP_OK) {
            set_error("Staging flash write failed");
        }
    }

    xSemaphoreGive(mtx_);
    in_write_.fetch_sub(1, std::memory_order_acq_rel);
    return ESP_OK; // Always ACK SCSI WRITE10 so host OS doesn't hang or reset USB
}

// -----------------------------------------------------------------------------
// Validation & IRAM Commit
// -----------------------------------------------------------------------------
esp_err_t Uf2Flasher::prepare_and_validate() {
    if (state_.load(std::memory_order_acquire) != State::ReadyToCommit) {
        return ESP_ERR_INVALID_STATE;
    }

    // Allocate 4 KiB DRAM working buffers for validation + IRAM commit
    if (!commit_buf_) {
        commit_buf_ = static_cast<uint32_t*>(
            heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!verify_buf_) {
        verify_buf_ = static_cast<uint32_t*>(
            heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (!commit_buf_ || !verify_buf_ ||
        !esp_ptr_in_dram(commit_buf_) || !esp_ptr_in_dram(verify_buf_) ||
        !esp_ptr_in_dram(sector_map_)) {
        set_error("Out of internal DRAM");
        return ESP_ERR_NO_MEM;
    }

    // Find first touched 64 KiB block
    uint32_t first_blk = NUM_ERASE_BLOCKS;
    for (uint32_t b = 0; b < NUM_ERASE_BLOCKS; ++b) {
        if ((sector_map_[b >> 3] & (1u << (b & 7u))) != 0u) {
            first_blk = b;
            break;
        }
    }
    if (first_blk >= NUM_ERASE_BLOCKS) {
        set_error("Empty UF2 image");
        return ESP_ERR_INVALID_SIZE;
    }

    // If factory partition (0x100000 -> block 0) was written, verify it contains
    // a valid ESP32-S3 application image header BEFORE detaching USB or touching flash.
    if ((sector_map_[0] & 1u) != 0u) {
        esp_err_t err = esp_flash_read(nullptr, commit_buf_, STAGE_BASE, 4096);
        if (err != ESP_OK) {
            set_error("Failed to read staged header");
            return err;
        }
        const auto* hdr = reinterpret_cast<const uint8_t*>(commit_buf_);
        const uint8_t  magic     = hdr[0];
        const uint8_t  seg_cnt   = hdr[1];
        const uint16_t chip_id   = rd_le16(hdr + 12);
        const uint32_t app_magic = rd_le32(hdr + 0x20);
        if (magic != ESP_IMAGE_MAGIC ||
            seg_cnt < 1u || seg_cnt > 16u ||
            chip_id != ESP_CHIP_ID_ESP32S3 ||
            app_magic != ESP_APP_DESC_MAGIC) {
            ESP_LOGE(TAG, "Invalid staged app header: magic=0x%02X segs=%u chip=0x%04X desc=0x%08lX",
                     magic, seg_cnt, chip_id, static_cast<unsigned long>(app_magic));
            set_error("Invalid ESP32-S3 app header");
            return ESP_ERR_INVALID_ARG;
        }
    }

    // Validation passed! Detach USB cleanly so no further host traffic can arrive.
    state_.store(State::Applying, std::memory_order_release);
    stop_usb_only();

    // Free Phase 1 staging buffers (no longer needed)
    if (block_map_)    { heap_caps_free(block_map_);    block_map_    = nullptr; }
    if (coalesce_buf_) { heap_caps_free(coalesce_buf_); coalesce_buf_ = nullptr; }

    // Compute pre-flight FNV-1a checksum of the first touched 4 KiB staging page
    // using the normal ESP-IDF flash API, to be verified again inside IRAM after
    // disabling caches and before erasing a single byte of [0x100000, 0x800000).
    first_stage_addr_ = STAGE_BASE + first_blk * ERASE_BLOCK_SIZE;
    esp_err_t err = esp_flash_read(nullptr, commit_buf_, first_stage_addr_, 4096);
    if (err != ESP_OK) {
        set_error("Pre-flight staging read failed");
        return err;
    }
    first_sector_fnv1a_ = fnv1a_32_words(commit_buf_, 4096u / 4u);

    ESP_LOGI(TAG, "Staged image verified! First block=%lu (stage=0x%06lX, fnv1a=0x%08lX)",
             static_cast<unsigned long>(first_blk),
             static_cast<unsigned long>(first_stage_addr_),
             static_cast<unsigned long>(first_sector_fnv1a_));
    return ESP_OK;
}

[[noreturn]] void Uf2Flasher::commit_and_reboot() {
    commit_staged_to_flash_and_reboot(
        esp_flash_default_chip,
        sector_map_,
        NUM_ERASE_BLOCKS,
        first_stage_addr_,
        first_sector_fnv1a_,
        commit_buf_,
        verify_buf_);
}

} // namespace gamebub::hal
