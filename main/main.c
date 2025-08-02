#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "driver/sdspi_host.h"
#include "driver/gpio.h"
#include "driver/i2s.h"
#include "esp_heap_caps.h"

#include "music_player.h"
#include "usb_uac.h"

static const char *TAG = "main";
bool i2s_initialized = false;
// I2S配置
#define I2S_NUM (i2s_port_t)(0)
#define I2S_MCLK_IO (0)
#define I2S_BCK_IO (10)
#define I2S_WS_IO (11)
#define I2S_DO_IO (12)

// SD卡配置
#define SDMMC_CLK_GPIO GPIO_NUM_2
#define SDMMC_CMD_GPIO GPIO_NUM_6
#define SDMMC_DATA0_GPIO GPIO_NUM_16
#define SDMMC_DATA1_GPIO GPIO_NUM_17
#define SDMMC_DATA2_GPIO GPIO_NUM_4
#define SDMMC_DATA3_GPIO GPIO_NUM_5
#define SD_DET_PIN GPIO_NUM_18
#define sdcard_mount_point "/sdcard"

static music_player_handle_t s_music_player = NULL;

// I2S初始化
void i2s_init(void){
    ESP_LOGI("I2S", "Starting I2S initialization...");
    
    i2s_config_t i2s_config = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
        .sample_rate = 44100,  // 降低采样率
        .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
        .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,  // 改为标准I2S格式
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 2,  // 最小DMA缓冲区数量
        .dma_buf_len = 256,  // 最小DMA缓冲区长度
        .use_apll = false,
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0,  // 自动计算
    };
    
    ESP_LOGI("I2S", "Installing I2S driver...");
    esp_err_t ret = i2s_driver_install(I2S_NUM, &i2s_config, 0, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE("I2S", "Failed to install I2S driver: %s", esp_err_to_name(ret));
        i2s_initialized = false;
        return;
    }
    
    ESP_LOGI("I2S", "I2S driver installed successfully");
    
    // 现在尝试配置引脚
    ESP_LOGI("I2S", "Setting I2S pins...");
    i2s_pin_config_t pin_config = {
        .mck_io_num = I2S_PIN_NO_CHANGE,  // 不使用MCLK
        .bck_io_num = I2S_BCK_IO,
        .ws_io_num = I2S_WS_IO,
        .data_out_num = I2S_DO_IO,
        .data_in_num = I2S_PIN_NO_CHANGE
    };
    
    ret = i2s_set_pin(I2S_NUM, &pin_config);
    if (ret != ESP_OK) {
        ESP_LOGE("I2S", "Failed to set I2S pins: %s", esp_err_to_name(ret));
        ESP_LOGI("I2S", "Uninstalling I2S driver due to pin configuration failure...");
        i2s_driver_uninstall(I2S_NUM);
        i2s_initialized = false;
        return;
    }
    
    ESP_LOGI("I2S", "I2S pins configured successfully");
    i2s_initialized = true;
    ESP_LOGI("I2S", "I2S initialization completed successfully");
}

// SD卡初始化
void mount_sd_card()
{
    esp_err_t ret;

    // 配置SD/MMC主机
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();

    // 自定义SD/MMC插槽引脚配置
    sdmmc_slot_config_t slot_config = {
        .clk = SDMMC_CLK_GPIO,  // CLK信号引脚
        .cmd = SDMMC_CMD_GPIO,  // CMD信号引脚
        .d0 = SDMMC_DATA0_GPIO, // D0信号引脚
        .d1 = SDMMC_DATA1_GPIO, // D1信号引脚 (4线模式)
        .d2 = SDMMC_DATA2_GPIO, // D2信号引脚 (4线模式)
        .d3 = SDMMC_DATA3_GPIO, // D3信号引脚 (4线模式)
        .cd = SD_DET_PIN,       // 卡检测引脚
        .wp = SDMMC_SLOT_NO_WP, // 不使用写保护引脚
        .width = 4,             // 总线宽度 (1或4)
        .flags = 0,             // 额外标志
    };

    // 挂载文件系统
    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024};

    sdmmc_card_t *card;
    ret = esp_vfs_fat_sdmmc_mount(sdcard_mount_point, &host, &slot_config, &mount_config, &card);

    if (ret != ESP_OK)
    {
        if (ret == ESP_FAIL)
        {
            ESP_LOGE(TAG, "Failed to mount filesystem. If you want the card to be formatted, set format_if_mount_failed = true.");
        }
        else
        {
            ESP_LOGE(TAG, "Failed to initialize the card (%s). Make sure SD card lines have pull-up resistors in place.", esp_err_to_name(ret));
        }
        return;
    }

    // 打印SD/MMC卡信息
    sdmmc_card_print_info(stdout, card);
}

// 音乐播放器事件回调
static void player_callback(music_player_event_t event, void *user_data) {
    switch (event) {
        case MUSIC_PLAYER_EVENT_STARTED:
            ESP_LOGI(TAG, "Playback started");
            break;
        case MUSIC_PLAYER_EVENT_FINISHED:
            ESP_LOGI(TAG, "Playback finished");
            break;
        case MUSIC_PLAYER_EVENT_STOPPED:
            ESP_LOGI(TAG, "Playback stopped");
            break;
        case MUSIC_PLAYER_EVENT_PAUSED:
            ESP_LOGI(TAG, "Playback paused");
            break;
        case MUSIC_PLAYER_EVENT_RESUMED:
            ESP_LOGI(TAG, "Playback resumed");
            break;
        case MUSIC_PLAYER_EVENT_TRACK_CHANGED:
            ESP_LOGI(TAG, "Track changed");
            break;
        case MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED:
            ESP_LOGI(TAG, "Output switched");
            break;
        case MUSIC_PLAYER_EVENT_UAC_CONNECTED:
            ESP_LOGI(TAG, "UAC device connected");
            break;
        case MUSIC_PLAYER_EVENT_UAC_DISCONNECTED:
            ESP_LOGI(TAG, "UAC device disconnected");
            break;
        case MUSIC_PLAYER_EVENT_COVER_EXTRACTED:
            ESP_LOGI(TAG, "Cover art extracted");
            break;
        default:
            break;
    }
}

void app_main(void) {
    //nvs_flash_init();
    
    // 设置日志级别以获得更多调试信息
    esp_log_level_set("MusicPlayer", ESP_LOG_DEBUG);
    
    // 初始化I2S（为自动切换做准备）
    i2s_init();
    
    // 初始化SD卡
    mount_sd_card();
    
    // 初始化UAC
    uac_init();
    
    // 等待一下让系统稳定
    vTaskDelay(pdMS_TO_TICKS(1000));
    
    // 配置音乐播放器
    music_player_config_t config = {
        .output_type = MUSIC_PLAYER_OUTPUT_UAC,
        .i2s_port = I2S_NUM,
        .input_buffer_size = 4096,   //缓冲区不能太小，否则没有声音
        .output_buffer_size = 4096,  // 
        .callback = player_callback,
        .user_data = NULL,
        .auto_switch_output = true,    // 启用自动切换输出
        .extract_cover = true,         // 启用封面提取
        .cover_save_path = "/sdcard/cover.jpg"  // 封面保存路径
    };
    
    ESP_ERROR_CHECK(music_player_init(&config, &s_music_player));
    
    // 启用UAC热插拔支持
    ESP_ERROR_CHECK(music_player_set_uac_hotplug(s_music_player, true));
    
    // 播放测试文件
    const char* test_files[] = {
        "/sdcard/1.MP3",
        "/sdcard/2.MP3",
        "/sdcard/3.MP3"
    };
    
    ESP_LOGI(TAG, "Starting music playback");
    music_player_set_volume(s_music_player, 0.3f); // 设置音量
    music_player_play_list(s_music_player, test_files, 3, 0);
    
    // 测试封面提取（尝试多个文件）
    ESP_LOGI(TAG, "Testing cover extraction...");
    for (int i = 0; i < 3; i++) {
        char cover_path[64];
        snprintf(cover_path, sizeof(cover_path), "/sdcard/cover_%d.jpg", i + 1);
        
        esp_err_t cover_ret = music_player_extract_cover(s_music_player, test_files[i], cover_path);
        if (cover_ret == ESP_OK) {
            ESP_LOGI(TAG, "Cover extraction successful for %s!", test_files[i]);
            break; // 找到一个有封面的文件就停止
        } else {
            ESP_LOGW(TAG, "Cover extraction failed for %s: %s", test_files[i], esp_err_to_name(cover_ret));
        }
    }
    
    // 主循环
    int loop_count = 0;
    bool last_uac_status = false;
    music_player_output_t last_output_type = MUSIC_PLAYER_OUTPUT_I2S;
    
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(3000)); // 减少检查间隔
        loop_count++;
        
        // 获取播放状态
        bool is_playing, is_paused;
        int current_track, total_tracks;
        if (music_player_get_state(s_music_player, &is_playing, &is_paused, &current_track, &total_tracks) == ESP_OK) {
            if (loop_count % 10 == 1) { // 每30秒显示一次详细状态
                ESP_LOGI(TAG, "=== Music Player Status ===");
                ESP_LOGI(TAG, "Playing: %d, Paused: %d, Track: %d/%d", 
                        is_playing, is_paused, current_track, total_tracks);
            }
        }
        
        // 获取UAC状态并检测变化
        bool uac_connected;
        if (music_player_get_uac_status(s_music_player, &uac_connected) == ESP_OK) {
            if (uac_connected != last_uac_status) {
                ESP_LOGI(TAG, "*** UAC Status Changed: %s ***", 
                        uac_connected ? "CONNECTED" : "DISCONNECTED");
                last_uac_status = uac_connected;
            }
        }
        
        // 获取当前输出类型并检测变化
        music_player_output_t output_type;
        if (music_player_get_output_type(s_music_player, &output_type) == ESP_OK) {
            if (output_type != last_output_type) {
                ESP_LOGI(TAG, "*** Output Changed: %s -> %s ***", 
                        (last_output_type == MUSIC_PLAYER_OUTPUT_UAC) ? "UAC" : "I2S",
                        (output_type == MUSIC_PLAYER_OUTPUT_UAC) ? "UAC" : "I2S");
                last_output_type = output_type;
            }
            
            // 每15秒显示一次当前输出类型
            if (loop_count % 5 == 0) {
                ESP_LOGI(TAG, "Current output: %s", 
                        (output_type == MUSIC_PLAYER_OUTPUT_UAC) ? "UAC" : "I2S");
            }
        }
        
        // 每30秒测试一次播放控制
        if (loop_count % 10 == 5 && is_playing && !is_paused) {
            ESP_LOGI(TAG, "=== Testing pause/resume ===");
            music_player_pause(s_music_player);
            vTaskDelay(pdMS_TO_TICKS(2000));
            music_player_resume(s_music_player);
        }
        
        // 每60秒测试一次下一首
        if (loop_count % 20 == 10 && is_playing) {
            ESP_LOGI(TAG, "=== Testing next track ===");
            music_player_next(s_music_player);
        }
    }
}
