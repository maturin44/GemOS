#pragma once

#include <cstdio>

#define ESP_LOGE(tag, fmt, ...) do { (void)(tag); std::fprintf(stderr, "[E][%s] " fmt "\n", (tag), ##__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, fmt, ...) do { (void)(tag); if (false) std::fprintf(stderr, "[W][%s] " fmt "\n", (tag), ##__VA_ARGS__); } while (0)
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); if (false) std::fprintf(stderr, "[I][%s] " fmt "\n", (tag), ##__VA_ARGS__); } while (0)
#define ESP_LOGD(tag, fmt, ...) do { (void)(tag); if (false) std::fprintf(stderr, "[D][%s] " fmt "\n", (tag), ##__VA_ARGS__); } while (0)
#define ESP_LOGV(tag, fmt, ...) do { (void)(tag); if (false) std::fprintf(stderr, "[V][%s] " fmt "\n", (tag), ##__VA_ARGS__); } while (0)
