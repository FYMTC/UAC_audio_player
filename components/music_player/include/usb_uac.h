#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include <stdbool.h>
#include "usb/uac_host.h"

#ifdef __cplusplus
extern "C" {
#endif

// UAC音频数据队列，用于传递解码后的音频数据
extern QueueHandle_t uac_audio_data_queue;

// UAC设备句柄
extern uac_host_device_handle_t s_spk_dev_handle;

/**
 * @brief UAC事件回调函数类型
 * @param connected 设备连接状态（true=连接，false=断开）
 * @param user_data 用户数据
 */
typedef void (*uac_event_callback_t)(bool connected, void *user_data);

/**
 * @brief 初始化UAC
 */
void uac_init(void);

/**
 * @brief 检查UAC设备是否连接
 * @return true 如果设备已连接，false 如果设备未连接
 */
bool uac_is_device_connected(void);

/**
 * @brief 设置UAC事件回调函数
 * @param callback 回调函数
 * @param user_data 用户数据
 */
void uac_set_event_callback(uac_event_callback_t callback, void *user_data);

/**
 * @brief 等待UAC设备连接
 * @param timeout_ms 超时时间（毫秒），-1表示无限等待，0表示不等待
 * @return true 如果设备连接，false 如果超时
 */
bool uac_wait_for_device(int timeout_ms);

/**
 * @brief UAC音频播放任务
 * @param pvParameters 任务参数
 */
void uac_audio_player_task(void *pvParameters);

#ifdef __cplusplus
}
#endif
