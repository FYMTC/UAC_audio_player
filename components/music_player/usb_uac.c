#include "usb_uac.h"
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "usb/usb_host.h"
#include "usb/uac_host.h"
// #include "esp_vfs_fat.h"
// #include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_defs.h"
#include <inttypes.h> // 包含 PRIu32 宏
#include "string.h"
#include "esp_audio_dec.h"//esp_audio_dec_out_frame_t
static const char *TAG = "UAC HOST";
// 定义USB主机任务的优先级为5
#define USB_HOST_TASK_PRIORITY 5
// 定义USB音频类（UAC）任务的优先级为5
#define UAC_TASK_PRIORITY 5
// 定义用户任务的优先级为2
#define USER_TASK_PRIORITY 2

// 定义BIT1_SPK_START宏，用于表示扬声器启动的位掩码，0x01左移0位，即0x01
#define BIT1_SPK_START (0x01 << 0)
// 定义默认的USB音频类（UAC）采样频率为48000Hz
#define DEFAULT_UAC_FREQ 48000
// 定义默认的USB音频类（UAC）位深度为16位
#define DEFAULT_UAC_BITS 16
// 定义默认的USB音频类（UAC）通道数为2（立体声）
#define DEFAULT_UAC_CH 2
// 定义USB主机任务堆栈大小"usb_events"
#define USB_HOST_TASK_STACK_SIZE 1024 * 4
// 定义USB音频类（UAC）任务堆栈大小 "uac_events"
#define UAC_TASK_STACK_SIZE 1024 * 4
// 定义USB音频类主机任务堆栈大小 "USB UAC Host"
#define USB_UAC_Host_STACK_SIZE 1024 * 6
// UAC播放任务堆栈大小
#define player_TASK_STACK_SIZE 1024 * 4

// 定义用于传递解码后音频数据的队列
QueueHandle_t uac_audio_data_queue;

static QueueHandle_t s_event_queue = NULL;          // 事件队列
uac_host_device_handle_t s_spk_dev_handle = NULL;   // USB音频设备句柄
static uint32_t s_spk_curr_freq = DEFAULT_UAC_FREQ; // 当前扬声器采样频率
static uint8_t s_spk_curr_bits = DEFAULT_UAC_BITS;  // 当前扬声器位深度
static uint8_t s_spk_curr_ch = DEFAULT_UAC_CH;      // 当前扬声器通道数

// UAC事件回调函数和用户数据
static uac_event_callback_t s_uac_event_callback = NULL;
static void *s_uac_callback_user_data = NULL;
static SemaphoreHandle_t s_uac_device_mutex = NULL; // UAC设备访问互斥锁

// USB音频设备回调函数声明
static void uac_device_callback(uac_host_device_handle_t uac_device_handle, const uac_host_device_event_t event, void *arg);

/**
 * @brief 事件组枚举
 *
 * APP_EVENT            - 通用控制事件
 * UAC_DRIVER_EVENT     - UAC主机驱动事件，如设备连接
 * UAC_DEVICE_EVENT     - UAC主机设备事件，如接收/发送完成，设备断开
 */
typedef enum
{
    APP_EVENT = 0,
    UAC_DRIVER_EVENT,
    UAC_DEVICE_EVENT,
} event_group_t;

/**
 * @brief 事件队列结构体
 *
 * 用于将UAC主机事件从回调函数传递到uac_lib_task
 */
typedef struct
{
    event_group_t event_group; // 事件组
    union
    {
        struct
        {
            uint8_t addr;                  // 设备地址
            uint8_t iface_num;             // 接口号
            uac_host_driver_event_t event; // 驱动事件
            void *arg;                     // 参数
        } driver_evt;                      // 驱动事件结构体
        struct
        {
            uac_host_device_handle_t handle; // 设备句柄
            uac_host_driver_event_t event;   // 驱动事件
            void *arg;                       // 参数
        } device_evt;                        // 设备事件结构体
    };
} s_event_queue_t;

/**
 * @brief USB音频设备回调函数
 *
 * @param uac_device_handle 设备句柄
 * @param event 事件类型
 * @param arg 参数
 */
static void uac_device_callback(uac_host_device_handle_t uac_device_handle, const uac_host_device_event_t event, void *arg)
{
    if (event == UAC_HOST_DRIVER_EVENT_DISCONNECTED)
    { // 设备断开事件
        // 线程安全地更新设备句柄
        if (xSemaphoreTake(s_uac_device_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_spk_dev_handle = NULL;
            xSemaphoreGive(s_uac_device_mutex);
        }
        
        ESP_LOGI(TAG, "UAC Device disconnected");
        
        // 调用用户事件回调
        if (s_uac_event_callback) {
            s_uac_event_callback(false, s_uac_callback_user_data);
        }
        
        ESP_ERROR_CHECK(uac_host_device_close(uac_device_handle)); // 关闭设备
        return;
    }
    // 将UAC设备事件发送到事件队列
    s_event_queue_t evt_queue = {
        .event_group = UAC_DEVICE_EVENT,
        .device_evt.handle = uac_device_handle,
        .device_evt.event = event,
        .device_evt.arg = arg};
    // 此处不应阻塞
    xQueueSend(s_event_queue, &evt_queue, 0);
}

/**
 * @brief USB主机库回调函数
 *
 * @param addr 设备地址
 * @param iface_num 接口号
 * @param event 事件类型
 * @param arg 参数
 */
static void uac_host_lib_callback(uint8_t addr, uint8_t iface_num, const uac_host_driver_event_t event, void *arg)
{
    // 将UAC驱动事件发送到事件队列
    s_event_queue_t evt_queue = {
        .event_group = UAC_DRIVER_EVENT,
        .driver_evt.addr = addr,
        .driver_evt.iface_num = iface_num,
        .driver_evt.event = event,
        .driver_evt.arg = arg};
    xQueueSend(s_event_queue, &evt_queue, 0);
}

/**
 * @brief 启动USB主机并处理常见的USB主机库事件
 *
 * @param arg 未使用
 */
static void usb_lib_task(void *arg)
{
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };

    ESP_ERROR_CHECK(usb_host_install(&host_config)); // 安装USB主机
    ESP_LOGI(TAG, "USB Host installed");
    xTaskNotifyGive(arg); // 通知任务

    while (true)
    {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags); // 处理USB主机事件
        // 在此示例中，只有一个客户端注册
        // 因此，一旦我们注销客户端，此调用必须成功返回ESP_OK
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS)
        {
            ESP_ERROR_CHECK(usb_host_device_free_all()); // 释放所有设备
            break;
        }
    }

    ESP_LOGI(TAG, "USB Host shutdown");
    // 清理USB主机
    vTaskDelay(10);                        // 短暂延迟以允许客户端清理
    ESP_ERROR_CHECK(usb_host_uninstall()); // 卸载USB主机
    vTaskDelete(NULL);                     // 删除任务
}

/**
 * @brief UAC库任务
 *
 * @param arg 未使用
 */
static void uac_lib_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY); // 等待通知
    uac_host_driver_config_t uac_config = {
        .create_background_task = true,
        .task_priority = UAC_TASK_PRIORITY,
        .stack_size = USB_UAC_Host_STACK_SIZE,
        .core_id = 0,
        .callback = uac_host_lib_callback,
        .callback_arg = NULL};

    ESP_ERROR_CHECK(uac_host_install(&uac_config)); // 安装UAC驱动
    ESP_LOGI(TAG, "UAC Class Driver installed");
    s_event_queue_t evt_queue = {0};
    while (1)
    {
        if (xQueueReceive(s_event_queue, &evt_queue, portMAX_DELAY))
        { // 接收事件
            if (UAC_DRIVER_EVENT == evt_queue.event_group)
            { // 驱动事件
                uac_host_driver_event_t event = evt_queue.driver_evt.event;
                uint8_t addr = evt_queue.driver_evt.addr;
                uint8_t iface_num = evt_queue.driver_evt.iface_num;
                switch (event)
                {
                case UAC_HOST_DRIVER_EVENT_TX_CONNECTED:
                { // 发送连接事件
                    uac_host_dev_info_t dev_info;
                    uac_host_device_handle_t uac_device_handle = NULL;
                    const uac_host_device_config_t dev_config = {
                        .addr = addr,
                        .iface_num = iface_num,
                        .buffer_size = 16000,
                        .buffer_threshold = 4000,
                        .callback = uac_device_callback,
                        .callback_arg = NULL,
                    };
                    ESP_ERROR_CHECK(uac_host_device_open(&dev_config, &uac_device_handle));  // 打开设备
                    ESP_ERROR_CHECK(uac_host_get_device_info(uac_device_handle, &dev_info)); // 获取设备信息
                    ESP_LOGI(TAG, "UAC Device connected: SPK");
                    uac_host_printf_device_param(uac_device_handle); // 打印设备参数
                    // 使用默认配置启动USB扬声器
                    const uac_host_stream_config_t stm_config = {
                        .channels = s_spk_curr_ch,
                        .bit_resolution = s_spk_curr_bits,
                        .sample_freq = s_spk_curr_freq,
                    };
                    esp_err_t err = uac_host_device_start(uac_device_handle, &stm_config); // 启动设备
                    if (err == ESP_ERR_NOT_SUPPORTED)
                    {
                        ESP_LOGE(TAG, "Unable to claim Interface, error: %s", esp_err_to_name(err)); // 接口不支持
                        // 处理错误，可能重试或中止操作
                        return;
                    }
                    ESP_ERROR_CHECK(err);
                    
                    // 线程安全地更新设备句柄
                    if (xSemaphoreTake(s_uac_device_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                        s_spk_dev_handle = uac_device_handle; // 更新设备句柄
                        xSemaphoreGive(s_uac_device_mutex);
                    }
                    
                    // 调用用户事件回调
                    if (s_uac_event_callback) {
                        s_uac_event_callback(true, s_uac_callback_user_data);
                    }

                    break;
                }
                case UAC_HOST_DRIVER_EVENT_RX_CONNECTED:
                { // 接收连接事件
                    // 此示例不支持麦克风
                    ESP_LOGI(TAG, "UAC Device connected: MIC");
                    break;
                }
                default:
                    break;
                }
            }
            else if (UAC_DEVICE_EVENT == evt_queue.event_group)
            { // 设备事件
                uac_host_device_event_t event = evt_queue.device_evt.event;
                switch (event)
                {
                case UAC_HOST_DRIVER_EVENT_DISCONNECTED: // 设备断开事件
                    s_spk_curr_bits = DEFAULT_UAC_BITS;  // 重置位深度
                    s_spk_curr_freq = DEFAULT_UAC_FREQ;  // 重置采样率
                    s_spk_curr_ch = DEFAULT_UAC_CH;      // 重置通道数
                    ESP_LOGI(TAG, "UAC Device disconnected");
                    break;
                case UAC_HOST_DEVICE_EVENT_RX_DONE: // 接收完成事件
                    break;
                case UAC_HOST_DEVICE_EVENT_TX_DONE: // 发送完成事件
                    break;
                case UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR: // 传输错误事件
                    break;
                default:
                    break;
                }
            }
            else if (APP_EVENT == evt_queue.event_group)
            { // 应用事件
                break;
            }
        }
    }

    ESP_LOGI(TAG, "UAC Driver uninstall");
    ESP_ERROR_CHECK(uac_host_uninstall()); // 卸载UAC驱动
}

void uac_audio_player_task(void *pvParameters)
{
    while (1)
    {
        esp_audio_dec_out_frame_t out_frame;
        if (xQueueReceive(uac_audio_data_queue, &out_frame, portMAX_DELAY) == pdTRUE)
        {
            if (out_frame.buffer)
            {
                // 线程安全地访问UAC设备句柄
                if (xSemaphoreTake(s_uac_device_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    if (s_spk_dev_handle) {
                        esp_err_t write_ret = uac_host_device_write(s_spk_dev_handle, out_frame.buffer, out_frame.decoded_size, pdMS_TO_TICKS(100));
                        if (write_ret != ESP_OK) {
                            ESP_LOGW(TAG, "Failed to write audio data to UAC device, error: %d", write_ret);
                        }
                    } else {
                        ESP_LOGW(TAG, "UAC device not available, dropping audio data");
                    }
                    xSemaphoreGive(s_uac_device_mutex);
                } else {
                    ESP_LOGW(TAG, "Failed to acquire UAC device mutex, dropping audio data");
                }
            }
        }
    }
}

/**
 * @brief 主函数，程序入口
 */
void uac_init(void)
{
    // 创建UAC设备访问互斥锁
    s_uac_device_mutex = xSemaphoreCreateMutex();
    if (!s_uac_device_mutex) {
        ESP_LOGE(TAG, "Failed to create UAC device mutex");
        return;
    }
    
    s_event_queue = xQueueCreate(10, sizeof(s_event_queue_t)); // 创建事件队列
    assert(s_event_queue != NULL);

    static TaskHandle_t uac_task_handle = NULL;
    BaseType_t ret = xTaskCreatePinnedToCore(uac_lib_task, "uac_events", UAC_TASK_STACK_SIZE, NULL,
                                             USER_TASK_PRIORITY, &uac_task_handle, 1); // 创建UAC任务
    assert(ret == pdTRUE);
    ret = xTaskCreatePinnedToCore(usb_lib_task, "usb_events", USB_HOST_TASK_STACK_SIZE, (void *)uac_task_handle,
                                  USB_HOST_TASK_PRIORITY, NULL, 1); // 创建USB主机任务
    assert(ret == pdTRUE);

    // 创建解码后音频数据队列
    uac_audio_data_queue = xQueueCreate(5, sizeof(esp_audio_dec_out_frame_t));
    if (uac_audio_data_queue == NULL)
    {
        ESP_LOGE(TAG, "Failed to create audio data queue");
        return;
    }
    TaskHandle_t uac_player_task_handle = NULL;
    // 创建播放任务
    xTaskCreatePinnedToCore(uac_audio_player_task, "uac_audio_player_task", player_TASK_STACK_SIZE, NULL, 3, &uac_player_task_handle, 1);
}

bool uac_is_device_connected(void) {
    bool connected = false;
    if (s_uac_device_mutex && xSemaphoreTake(s_uac_device_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        connected = (s_spk_dev_handle != NULL);
        xSemaphoreGive(s_uac_device_mutex);
    }
    return connected;
}

void uac_set_event_callback(uac_event_callback_t callback, void *user_data) {
    s_uac_event_callback = callback;
    s_uac_callback_user_data = user_data;
}

bool uac_wait_for_device(int timeout_ms) {
    if (timeout_ms == 0) {
        return uac_is_device_connected();
    }
    
    TickType_t start_time = xTaskGetTickCount();
    TickType_t timeout_ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    
    while (1) {
        if (uac_is_device_connected()) {
            return true;
        }
        
        if (timeout_ms >= 0) {
            TickType_t elapsed = xTaskGetTickCount() - start_time;
            if (elapsed >= timeout_ticks) {
                break;
            }
        }
        
        vTaskDelay(pdMS_TO_TICKS(50)); // 50ms检查间隔
    }
    
    return false;
}