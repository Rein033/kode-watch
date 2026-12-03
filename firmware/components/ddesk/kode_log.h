/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file kode_log.h
 * @brief Inside Kode-watch OS there is no kode-sdk: its KLOG lines go to ESP-IDF's log.
 */
#ifndef KODE_LOG_SHIM_H_
#define KODE_LOG_SHIM_H_

#include "esp_log.h"

#define KLOG_E(tag, ...) ESP_LOGE(tag, __VA_ARGS__)
#define KLOG_W(tag, ...) ESP_LOGW(tag, __VA_ARGS__)
#define KLOG_I(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#define KLOG_N(tag, ...) ESP_LOGI(tag, __VA_ARGS__)
#define KLOG_D(tag, ...) ESP_LOGD(tag, __VA_ARGS__)

#endif /* KODE_LOG_SHIM_H_ */
