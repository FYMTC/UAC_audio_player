#include "music_player.h"
#include "audio_decoder.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "driver/i2s.h"
#include "usb_uac.h"
#include "usb/uac_host.h"
#include <string.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include "esp_vfs_fat.h"

static const char *TAG = "MusicPlayer";

typedef enum {
    PLAYER_CMD_PLAY,
    PLAYER_CMD_STOP,
    PLAYER_CMD_PAUSE,
    PLAYER_CMD_RESUME,
    PLAYER_CMD_SET_VOLUME,
    PLAYER_CMD_PREV, // 上一首
    PLAYER_CMD_NEXT, // 下一首
    PLAYER_CMD_SWITCH_OUTPUT,   // 切换输出设备
    PLAYER_CMD_GET_STATE        // 获取状态
} player_cmd_t;

typedef struct {
    music_player_config_t config;
    TaskHandle_t play_task;
    QueueHandle_t control_queue;
    SemaphoreHandle_t state_mutex;      // 状态互斥锁
    bool is_playing;
    bool is_paused;
    bool stop_requested;                // 停止请求标志
    audio_decoder_t decoder;
    float volume; // 0.0~1.0
    // 播放列表相关
    const char **playlist;
    int playlist_count;
    int play_index;
    char **playlist_alloc; // 需要释放的路径指针数组
    int playlist_alloc_count;
    // 防抖相关
    TickType_t last_cmd_time;           // 上次命令时间
    player_cmd_t last_cmd;              // 上次命令类型
    // UAC热插拔支持
    bool uac_hotplug_enabled;           // UAC热插拔功能启用标志
    SemaphoreHandle_t uac_mutex;        // UAC访问互斥锁
} music_player_t;

// UAC事件回调函数，用于处理UAC设备连接/断开事件
static void music_player_uac_event_callback(bool connected, void *user_data) {
    music_player_t *player = (music_player_t *)user_data;
    if (!player) return;
    
    ESP_LOGI(TAG, "UAC device %s", connected ? "connected" : "disconnected");
    
    if (player->config.callback) {
        if (connected) {
            player->config.callback(MUSIC_PLAYER_EVENT_UAC_CONNECTED, player->config.user_data);
            
            // 如果当前正在播放且启用了自动切换，则切换到UAC输出
            if (player->config.auto_switch_output && player->is_playing) {
                if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                    if (player->config.output_type == MUSIC_PLAYER_OUTPUT_I2S) {
                        ESP_LOGI(TAG, "UAC reconnected, auto switching from I2S to UAC output");
                        player->config.output_type = MUSIC_PLAYER_OUTPUT_UAC;
                        if (!player->config.uac_queue) {
                            player->config.uac_queue = uac_audio_data_queue;
                        }
                        player->config.callback(MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED, player->config.user_data);
                    }
                    xSemaphoreGive(player->state_mutex);
                }
            }
        } else {
            player->config.callback(MUSIC_PLAYER_EVENT_UAC_DISCONNECTED, player->config.user_data);
        }
    }
}

typedef struct {
    player_cmd_t cmd;
    const char *file_path; // Only used for PLAY command
    float volume; // Only用于SET_VOLUME
    int playlist_count; // 用于PLAY命令，播放列表数量
    const char **playlist; // 用于PLAY命令，播放列表
    int play_index; // 用于PLAY命令，当前播放索引
    music_player_output_t output_type; // 用于SWITCH_OUTPUT命令
    // 用于GET_STATE命令的返回值
    bool *ret_is_playing;
    bool *ret_is_paused;
    int *ret_current_track;
    int *ret_total_tracks;
    SemaphoreHandle_t response_sem;     // 响应信号量
} player_cmd_msg_t;

// 音量缩放函数（16bit音频）
static void apply_volume(void *buffer, size_t bytes, float volume) {
    if (volume >= 0.99f && volume <= 1.01f) return;
    int16_t *samples = (int16_t *)buffer;
    size_t count = bytes / 2;
    for (size_t i = 0; i < count; ++i) {
        int32_t v = (int32_t)(samples[i] * volume);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        samples[i] = (int16_t)v;
    }
}

// 播放单个文件的函数
static esp_err_t play_single_file(music_player_t *player, const char *file_path) {
    ESP_LOGI(TAG, "Playing file: %s", file_path);
    
    FILE *file = fopen(file_path, "rb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to open file: %s", file_path);
        return ESP_ERR_NOT_FOUND;
    }

    // 跳过MP3文件头部ID3v2标签
    unsigned char id3_header[10];
    long mp3_data_offset = 0;
    if (fread(id3_header, 1, 10, file) == 10) {
        if (memcmp(id3_header, "ID3", 3) == 0) {
            int tag_size = ((id3_header[6] & 0x7F) << 21) |
                           ((id3_header[7] & 0x7F) << 14) |
                           ((id3_header[8] & 0x7F) << 7)  |
                           (id3_header[9] & 0x7F);
            tag_size += 10; // header本身长度
            fseek(file, tag_size, SEEK_SET);
            ESP_LOGI(TAG, "Skip ID3v2 tag, size: %d bytes", tag_size);
            mp3_data_offset = tag_size;
        } else {
            fseek(file, 0, SEEK_SET);
        }
    } else {
        fseek(file, 0, SEEK_SET);
    }

    // 继续查找第一个MP3帧同步头（0xFFE0~0xFFFF）
    long sync_offset = 0;
    unsigned char sync_buf[2];
    while (fread(sync_buf, 1, 2, file) == 2) {
        if (sync_buf[0] == 0xFF && (sync_buf[1] & 0xE0) == 0xE0) {
            // 找到同步头
            fseek(file, -2, SEEK_CUR);
            sync_offset = ftell(file);
            ESP_LOGI(TAG, "Found MP3 sync header at offset: %ld", sync_offset);
            break;
        }
        // 回退1字节，继续查找
        fseek(file, -1, SEEK_CUR);
    }
    if (sync_offset == 0) {
        ESP_LOGW(TAG, "No MP3 sync header found after ID3v2 tag, may not be a valid MP3 file");
        fseek(file, mp3_data_offset, SEEK_SET); // 回到ID3v2后
    }

    // Initialize decoder
    esp_err_t ret = audio_decoder_open(&player->decoder);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open decoder");
        fclose(file);
        return ret;
    }

    // Playback loop
    uint8_t *input_buffer = heap_caps_malloc(player->config.input_buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *output_buffer = heap_caps_malloc(player->config.output_buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *temp_buffer = heap_caps_malloc(player->config.input_buffer_size * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t temp_buffer_len = 0;
    
    if (!input_buffer || !output_buffer || !temp_buffer) {
        ESP_LOGE(TAG, "Failed to allocate buffers");
        fclose(file);
        if (input_buffer) free(input_buffer);
        if (output_buffer) free(output_buffer);
        if (temp_buffer) free(temp_buffer);
        audio_decoder_close(&player->decoder);
        return ESP_ERR_NO_MEM;
    }

    esp_audio_dec_in_raw_t raw = {
        .buffer = NULL,
        .len = 0,
        .consumed = 0,
    //    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE
    };
    esp_audio_dec_out_frame_t frame = {
        .buffer = output_buffer,
        .len = player->config.output_buffer_size,
        .needed_size = 0,
        .decoded_size = 0
    };

    bool file_complete = false;
    bool playback_error = false;

    while (!player->stop_requested && !file_complete && !playback_error) {
        if (player->is_paused) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        
        size_t bytes_read = fread(input_buffer, 1, player->config.input_buffer_size, file);
        if (ferror(file)) {
            ESP_LOGE(TAG, "Error reading file");
            playback_error = true;
            break;
        }
        if (bytes_read == 0) {
            file_complete = true;
            break;
        }
        
        // 拼接剩余数据和新数据
        memcpy(temp_buffer + temp_buffer_len, input_buffer, bytes_read);
        raw.buffer = temp_buffer;
        raw.len = temp_buffer_len + bytes_read;
        raw.consumed = 0;

        while (raw.len > 1440 && !player->stop_requested) {
            if (player->is_paused) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            
            esp_err_t decode_ret = audio_decoder_process(&player->decoder, &raw, &frame);
            if (decode_ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                uint8_t *new_buffer = heap_caps_realloc(output_buffer, frame.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!new_buffer) {
                    ESP_LOGE(TAG, "Failed to realloc output buffer");
                    playback_error = true;
                    break;
                }
                output_buffer = new_buffer;
                frame.buffer = new_buffer;
                frame.len = frame.needed_size;
                continue;
            }
            if (decode_ret != ESP_OK) {
                ESP_LOGE(TAG, "Decoding error: %d", decode_ret);
                playback_error = true;
                break;
            }
            
            // 应用音量缩放
            apply_volume(frame.buffer, frame.decoded_size, player->volume);
            
            // 输出音频数据
            if (player->config.output_type == MUSIC_PLAYER_OUTPUT_I2S) {
                size_t bytes_written = 0;
                i2s_write(player->config.i2s_port, frame.buffer, frame.decoded_size, &bytes_written, portMAX_DELAY);
            } else if (player->config.output_type == MUSIC_PLAYER_OUTPUT_UAC && player->config.uac_queue) {
                // 线程安全的UAC访问
                if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    // 检查UAC设备是否连接
                    bool uac_connected = uac_is_device_connected();
                    
                    if (uac_connected) {
                        esp_audio_dec_out_frame_t send_frame = frame;
                        if (xQueueSend(player->config.uac_queue, &send_frame, pdMS_TO_TICKS(50)) != pdTRUE) {
                            ESP_LOGW(TAG, "UAC queue full, dropping audio data");
                        }
                    } else if (player->uac_hotplug_enabled) {
                        // UAC设备未连接，且启用了热插拔支持
                        if (player->config.auto_switch_output) {
                            // 自动切换到I2S输出
                            ESP_LOGI(TAG, "UAC disconnected, auto switching to I2S output");
                            player->config.output_type = MUSIC_PLAYER_OUTPUT_I2S;
                            if (player->config.callback) {
                                xSemaphoreGive(player->uac_mutex);
                                player->config.callback(MUSIC_PLAYER_EVENT_UAC_DISCONNECTED, player->config.user_data);
                                player->config.callback(MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED, player->config.user_data);
                                if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
                                    playback_error = true;
                                    break;
                                }
                            }
                            // 输出到I2S
                            xSemaphoreGive(player->uac_mutex);
                            size_t bytes_written = 0;
                            i2s_write(player->config.i2s_port, frame.buffer, frame.decoded_size, &bytes_written, portMAX_DELAY);
                            if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
                                playback_error = true;
                                break;
                            }
                        } else {
                            // 等待UAC设备重新连接，减少等待时间以提高响应性
                            ESP_LOGD(TAG, "UAC device not connected, waiting...");
                            xSemaphoreGive(player->uac_mutex);
                            vTaskDelay(pdMS_TO_TICKS(50));
                            if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
                                playback_error = true;
                                break;
                            }
                        }
                    }
                    xSemaphoreGive(player->uac_mutex);
                } else {
                    ESP_LOGE(TAG, "Failed to acquire UAC mutex");
                    playback_error = true;
                    break;
                }
            }
            
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }
        
        // 剩余未解码数据保存到temp_buffer
        if (raw.len > 0 && raw.len <= player->config.input_buffer_size * 2) {
            memmove(temp_buffer, raw.buffer, raw.len);
            temp_buffer_len = raw.len;
        } else {
            temp_buffer_len = 0;
        }
    }

    // Cleanup
    fclose(file);
    free(input_buffer);
    free(output_buffer);
    free(temp_buffer);
    audio_decoder_close(&player->decoder);

    if (playback_error) {
        return ESP_FAIL;
    } else if (file_complete) {
        return ESP_OK;
    } else {
        return ESP_ERR_TIMEOUT; // stopped
    }
}

static void music_player_task(void *arg) {
    music_player_t *player = (music_player_t *)arg;
    player_cmd_msg_t msg;
    
    // 初始化状态
    player->volume = 1.0f;
    player->playlist = NULL;
    player->playlist_count = 0;
    player->play_index = 0;
    player->stop_requested = false;
    player->last_cmd_time = 0;
    player->last_cmd = PLAYER_CMD_STOP;
    char current_file[256] = {0};
    
    while (1) {
        // 使用较短的超时时间，以便及时响应停止请求
        if (xQueueReceive(player->control_queue, &msg, pdMS_TO_TICKS(100))) {
            TickType_t current_time = xTaskGetTickCount();
            
            // 防抖处理：相同命令在100ms内只执行一次（PLAY命令除外）
            if (msg.cmd != PLAYER_CMD_PLAY && msg.cmd == player->last_cmd && 
                (current_time - player->last_cmd_time) < pdMS_TO_TICKS(100)) {
                if (msg.response_sem) {
                    xSemaphoreGive(msg.response_sem);
                }
                continue;
            }
            
            player->last_cmd = msg.cmd;
            player->last_cmd_time = current_time;
            
            // 获取状态锁
            if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                switch (msg.cmd) {
                    case PLAYER_CMD_SWITCH_OUTPUT:
                        ESP_LOGI(TAG, "Switching output from %s to %s", 
                            player->config.output_type == MUSIC_PLAYER_OUTPUT_I2S ? "I2S" : "UAC",
                            msg.output_type == MUSIC_PLAYER_OUTPUT_I2S ? "I2S" : "UAC");
                        
                        // 线程安全的输出切换
                        if (msg.output_type == MUSIC_PLAYER_OUTPUT_UAC) {
                            if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                                if (uac_is_device_connected()) {
                                    player->config.output_type = msg.output_type;
                                    if (!player->config.uac_queue) {
                                        player->config.uac_queue = uac_audio_data_queue;
                                    }
                                    if (player->config.callback) {
                                        player->config.callback(MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED, player->config.user_data);
                                    }
                                } else {
                                    ESP_LOGW(TAG, "Cannot switch to UAC: device not connected");
                                }
                                xSemaphoreGive(player->uac_mutex);
                            }
                        } else {
                            player->config.output_type = msg.output_type;
                            if (player->config.callback) {
                                player->config.callback(MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED, player->config.user_data);
                            }
                        }
                        break;
                        
                    case PLAYER_CMD_GET_STATE:
                        if (msg.ret_is_playing) *msg.ret_is_playing = player->is_playing;
                        if (msg.ret_is_paused) *msg.ret_is_paused = player->is_paused;
                        if (msg.ret_current_track) *msg.ret_current_track = player->playlist ? player->play_index : -1;
                        if (msg.ret_total_tracks) *msg.ret_total_tracks = player->playlist_count;
                        break;
                        
                    case PLAYER_CMD_SET_VOLUME:
                        if (msg.volume < 0.0f) msg.volume = 0.0f;
                        if (msg.volume > 1.0f) msg.volume = 1.0f;
                        player->volume = msg.volume;
                        ESP_LOGI(TAG, "Set volume: %.2f", player->volume);
                        break;
                        
                    case PLAYER_CMD_STOP:
                        player->stop_requested = true;
                        player->is_playing = false;
                        player->is_paused = false;
                        if (player->config.callback) {
                            player->config.callback(MUSIC_PLAYER_EVENT_STOPPED, player->config.user_data);
                        }
                        break;
                        
                    case PLAYER_CMD_PAUSE:
                        if (player->is_playing && !player->is_paused) {
                            player->is_paused = true;
                            if (player->config.callback) {
                                player->config.callback(MUSIC_PLAYER_EVENT_PAUSED, player->config.user_data);
                            }
                        }
                        break;
                        
                    case PLAYER_CMD_RESUME:
                        if (player->is_playing && player->is_paused) {
                            player->is_paused = false;
                            if (player->config.callback) {
                                player->config.callback(MUSIC_PLAYER_EVENT_RESUMED, player->config.user_data);
                            }
                        }
                        break;
                        
                    case PLAYER_CMD_PREV:
                        if (player->playlist && player->playlist_count > 0) {
                            int old_index = player->play_index;
                            player->play_index = (player->play_index - 1 + player->playlist_count) % player->playlist_count;
                            if (player->play_index >= 0 && player->play_index < player->playlist_count) {
                                strncpy(current_file, player->playlist[player->play_index], sizeof(current_file)-1);
                                current_file[sizeof(current_file)-1] = '\0';
                                player->stop_requested = true; // 停止当前播放
                                if (player->config.callback && old_index != player->play_index) {
                                    player->config.callback(MUSIC_PLAYER_EVENT_TRACK_CHANGED, player->config.user_data);
                                }
                            }
                        }
                        break;
                        
                    case PLAYER_CMD_NEXT:
                        if (player->playlist && player->playlist_count > 0) {
                            int old_index = player->play_index;
                            player->play_index = (player->play_index + 1) % player->playlist_count;
                            if (player->play_index >= 0 && player->play_index < player->playlist_count) {
                                strncpy(current_file, player->playlist[player->play_index], sizeof(current_file)-1);
                                current_file[sizeof(current_file)-1] = '\0';
                                player->stop_requested = true; // 停止当前播放
                                if (player->config.callback && old_index != player->play_index) {
                                    player->config.callback(MUSIC_PLAYER_EVENT_TRACK_CHANGED, player->config.user_data);
                                }
                            }
                        }
                        break;
                        
                    case PLAYER_CMD_PLAY: {
                        // 支持播放列表
                        if (msg.playlist && msg.playlist_count > 0) {
                            player->playlist = msg.playlist;
                            player->playlist_count = msg.playlist_count;
                            player->play_index = (msg.play_index >= 0 && msg.play_index < msg.playlist_count) ? msg.play_index : 0;
                            strncpy(current_file, player->playlist[player->play_index], sizeof(current_file)-1);
                            current_file[sizeof(current_file)-1] = '\0';
                        } else if (msg.file_path) {
                            player->playlist = NULL;
                            player->playlist_count = 0;
                            player->play_index = 0;
                            strncpy(current_file, msg.file_path, sizeof(current_file)-1);
                            current_file[sizeof(current_file)-1] = '\0';
                        } else {
                            break;
                        }
                        
                        // 设置播放状态
                        player->is_playing = true;
                        player->is_paused = false;
                        player->stop_requested = false;
                        
                        // 释放状态锁，播放过程中不锁定
                        xSemaphoreGive(player->state_mutex);
                        
                        if (player->config.callback) {
                            player->config.callback(MUSIC_PLAYER_EVENT_STARTED, player->config.user_data);
                        }
                        
                        // 播放循环
                        while (strlen(current_file) > 0 && !player->stop_requested) {
                            esp_err_t play_ret = play_single_file(player, current_file);
                            
                            // 检查是否需要自动播放下一首
                            if (play_ret == ESP_OK && !player->stop_requested && 
                                player->playlist && player->playlist_count > 0) {
                                
                                if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                                    int old_index = player->play_index;
                                    player->play_index = (player->play_index + 1) % player->playlist_count;
                                    if (player->play_index < player->playlist_count) {
                                        strncpy(current_file, player->playlist[player->play_index], sizeof(current_file)-1);
                                        current_file[sizeof(current_file)-1] = '\0';
                                        if (player->config.callback && old_index != player->play_index) {
                                            player->config.callback(MUSIC_PLAYER_EVENT_TRACK_CHANGED, player->config.user_data);
                                        }
                                        if (player->config.callback) {
                                            player->config.callback(MUSIC_PLAYER_EVENT_FINISHED, player->config.user_data);
                                        }
                                        xSemaphoreGive(player->state_mutex);
                                        continue; // 继续播放下一首
                                    } else {
                                        current_file[0] = '\0'; // 播放列表结束
                                        xSemaphoreGive(player->state_mutex);
                                    }
                                }
                            }
                            break; // 结束播放循环
                        }
                        
                        // 更新播放状态
                        if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                            player->is_playing = false;
                            player->is_paused = false;
                            
                            if (player->config.callback) {
                                if (player->stop_requested) {
                                    player->config.callback(MUSIC_PLAYER_EVENT_STOPPED, player->config.user_data);
                                } else {
                                    player->config.callback(MUSIC_PLAYER_EVENT_FINISHED, player->config.user_data);
                                }
                            }
                            xSemaphoreGive(player->state_mutex);
                        }
                        
                        // 重新获取状态锁（为了保持一致性）
                        if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
                            continue;
                        }
                        break;
                    }
                }
                
                xSemaphoreGive(player->state_mutex);
            }
            
            // 发送响应信号量
            if (msg.response_sem) {
                xSemaphoreGive(msg.response_sem);
            }
        }
    }
    vTaskDelete(NULL);
}

esp_err_t music_player_init(const music_player_config_t *config, music_player_handle_t *handle) {
    if (!config || !handle) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = calloc(1, sizeof(music_player_t));
    if (!player) {
        return ESP_ERR_NO_MEM;
    }

    memcpy(&player->config, config, sizeof(music_player_config_t));
    
    // 创建状态互斥锁
    player->state_mutex = xSemaphoreCreateMutex();
    if (!player->state_mutex) {
        free(player);
        return ESP_ERR_NO_MEM;
    }
    
    // 创建UAC访问互斥锁
    player->uac_mutex = xSemaphoreCreateMutex();
    if (!player->uac_mutex) {
        vSemaphoreDelete(player->state_mutex);
        free(player);
        return ESP_ERR_NO_MEM;
    }
    
    // 初始化UAC热插拔支持（默认启用）
    player->uac_hotplug_enabled = true;
    
    player->control_queue = xQueueCreate(10, sizeof(player_cmd_msg_t)); // 增加队列大小
    if (!player->control_queue) {
        vSemaphoreDelete(player->uac_mutex);
        vSemaphoreDelete(player->state_mutex);
        free(player);
        return ESP_ERR_NO_MEM;
    }

    // Initialize audio decoder
    esp_err_t ret = audio_decoder_init(&player->decoder);
    if (ret != ESP_OK) {
        vQueueDelete(player->control_queue);
        vSemaphoreDelete(player->uac_mutex);
        vSemaphoreDelete(player->state_mutex);
        free(player);
        return ret;
    }

    // 如果输出方式为UAC，自动赋值uac_queue
    if (config->output_type == MUSIC_PLAYER_OUTPUT_UAC && !config->uac_queue) {
        player->config.uac_queue = uac_audio_data_queue;
    }

    // 设置UAC事件回调
    uac_set_event_callback(music_player_uac_event_callback, player);

    // Create player task with smaller stack for ESP32-S3
    BaseType_t task_ret = xTaskCreate(music_player_task, "music_player", 4096, player, 5, &player->play_task);
    if (task_ret != pdPASS) {
        audio_decoder_deinit(&player->decoder);
        vQueueDelete(player->control_queue);
        vSemaphoreDelete(player->uac_mutex);
        vSemaphoreDelete(player->state_mutex);
        free(player);
        return ESP_ERR_NO_MEM;
    }

    *handle = player;
    return ESP_OK;
}

esp_err_t music_player_play(music_player_handle_t handle, const char *file_path) {
    if (!handle || !file_path) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_PLAY,
        .file_path = file_path,
        .response_sem = NULL
    };

    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t music_player_stop(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_STOP,
        .response_sem = NULL
    };

    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t music_player_pause(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_PAUSE,
        .response_sem = NULL
    };

    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t music_player_resume(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_RESUME,
        .response_sem = NULL
    };

    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t music_player_set_volume(music_player_handle_t handle, float volume) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_SET_VOLUME,
        .volume = volume,
        .response_sem = NULL
    };
    
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    
    return ESP_OK;
}

esp_err_t music_player_switch_output(music_player_handle_t handle, music_player_output_t output_type) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_SWITCH_OUTPUT,
        .output_type = output_type,
        .response_sem = NULL
    };
    
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    
    return ESP_OK;
}

esp_err_t music_player_get_state(music_player_handle_t handle, bool *is_playing, bool *is_paused, int *current_track, int *total_tracks) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    SemaphoreHandle_t response_sem = xSemaphoreCreateBinary();
    if (!response_sem) {
        return ESP_ERR_NO_MEM;
    }
    
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_GET_STATE,
        .ret_is_playing = is_playing,
        .ret_is_paused = is_paused,
        .ret_current_track = current_track,
        .ret_total_tracks = total_tracks,
        .response_sem = response_sem
    };
    
    esp_err_t ret = ESP_OK;
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ret = ESP_ERR_TIMEOUT;
    } else {
        if (xSemaphoreTake(response_sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ret = ESP_ERR_TIMEOUT;
        }
    }
    
    vSemaphoreDelete(response_sem);
    return ret;
}

esp_err_t music_player_deinit(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    
    // Stop any ongoing playback
    music_player_stop(handle);
    
    // Wait a bit for task to stop
    vTaskDelay(pdMS_TO_TICKS(200));
    
    // Delete task
    if (player->play_task) {
        vTaskDelete(player->play_task);
    }
    
    // Cleanup decoder
    audio_decoder_deinit(&player->decoder);
    
    // Delete queue and mutexes
    if (player->control_queue) {
        vQueueDelete(player->control_queue);
    }
    if (player->state_mutex) {
        vSemaphoreDelete(player->state_mutex);
    }
    if (player->uac_mutex) {
        vSemaphoreDelete(player->uac_mutex);
    }
    
    // 释放playlist_alloc
    if (player->playlist_alloc) {
        for (int i = 0; i < player->playlist_alloc_count; ++i) {
            free(player->playlist_alloc[i]);
        }
        free(player->playlist_alloc);
    }
    
    // Free player structure
    free(player);
    return ESP_OK;
}

esp_err_t music_player_play_list(music_player_handle_t handle, const char **playlist, int playlist_count, int start_index) {
    if (!handle || !playlist || playlist_count <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_PLAY,
        .playlist = playlist,
        .playlist_count = playlist_count,
        .play_index = start_index,
        .response_sem = NULL
    };
    
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    
    return ESP_OK;
}

esp_err_t music_player_prev(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_PREV,
        .response_sem = NULL
    };
    
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    
    return ESP_OK;
}

esp_err_t music_player_next(music_player_handle_t handle) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    player_cmd_msg_t msg = {
        .cmd = PLAYER_CMD_NEXT,
        .response_sem = NULL
    };
    
    if (xQueueSend(player->control_queue, &msg, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    
    return ESP_OK;
}

esp_err_t music_player_scan_and_play_list(music_player_handle_t handle, const char *dir_path, const char **exts, int ext_count) {
    if (!handle || !dir_path || !exts || ext_count <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    
    music_player_t *player = (music_player_t *)handle;
    char **playlist = calloc(64, sizeof(char*));
    if (!playlist) {
        return ESP_ERR_NO_MEM;
    }
    
    int playlist_count = 0;
    DIR *dir = opendir(dir_path);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && playlist_count < 64) {
            if (entry->d_type == DT_REG) {
                const char *name = entry->d_name;
                for (int i = 0; i < ext_count; ++i) {
                    size_t len = strlen(name);
                    size_t extlen = strlen(exts[i]);
                    if (len > extlen && strcasecmp(name + len - extlen, exts[i]) == 0) {
                        char *fullpath = malloc(strlen(dir_path) + strlen(name) + 2);
                        if (fullpath) {
                            sprintf(fullpath, "%s/%s", dir_path, name);
                            playlist[playlist_count++] = fullpath;
                        }
                        break;
                    }
                }
            }
        }
        closedir(dir);
    }
    
    // 释放旧的playlist_alloc
    if (player->playlist_alloc) {
        for (int i = 0; i < player->playlist_alloc_count; ++i) {
            free(player->playlist_alloc[i]);
        }
        free(player->playlist_alloc);
        player->playlist_alloc = NULL;
        player->playlist_alloc_count = 0;
    }
    
    if (playlist_count > 0) {
        player->playlist_alloc = playlist;
        player->playlist_alloc_count = playlist_count;
        return music_player_play_list(handle, (const char **)playlist, playlist_count, 0);
    } else {
        free(playlist);
        return ESP_FAIL;
    }
}

// MP3 ID3v2封面提取函数
static esp_err_t extract_mp3_cover_from_file(const char *file_path, const char *save_path) {
    FILE *file = fopen(file_path, "rb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to open MP3 file: %s", file_path);
        return ESP_ERR_NOT_FOUND;
    }

    // 读取ID3v2头部
    unsigned char id3_header[10];
    if (fread(id3_header, 1, 10, file) != 10) {
        fclose(file);
        return ESP_ERR_INVALID_SIZE;
    }

    // 检查ID3v2标签
    if (memcmp(id3_header, "ID3", 3) != 0) {
        ESP_LOGW(TAG, "No ID3v2 tag found in file: %s", file_path);
        fclose(file);
        return ESP_ERR_NOT_FOUND;
    }

    // 解析标签大小
    int tag_size = ((id3_header[6] & 0x7F) << 21) |
                   ((id3_header[7] & 0x7F) << 14) |
                   ((id3_header[8] & 0x7F) << 7) |
                   (id3_header[9] & 0x7F);

    ESP_LOGI(TAG, "ID3v2 tag version: %d.%d, size: %d bytes", id3_header[3], id3_header[4], tag_size);

    // 查找APIC帧（封面图片）
    unsigned char frame_header[10];
    int bytes_read = 0;
    bool found_apic = false;
    int frame_count = 0;
    
    while (bytes_read < tag_size - 10) {
        if (fread(frame_header, 1, 10, file) != 10) {
            ESP_LOGW(TAG, "Failed to read frame header at offset %d", bytes_read);
            break;
        }
        bytes_read += 10;
        frame_count++;

        // 检查帧ID（前4字节）
        char frame_id[5] = {0};
        memcpy(frame_id, frame_header, 4);
        
        int frame_size = (frame_header[4] << 24) | (frame_header[5] << 16) | 
                       (frame_header[6] << 8) | frame_header[7];
        
        ESP_LOGD(TAG, "Frame #%d: ID='%s', size=%d", frame_count, frame_id, frame_size);

        // 检查APIC帧
        if (memcmp(frame_header, "APIC", 4) == 0) {
            found_apic = true;
            ESP_LOGI(TAG, "Found APIC frame, size: %d bytes", frame_size);

            if (frame_size > 0 && frame_size < 2 * 1024 * 1024) { // 最大2MB
                unsigned char *apic_data = malloc(frame_size);
                if (!apic_data) {
                    ESP_LOGE(TAG, "Failed to allocate memory for APIC data");
                    fclose(file);
                    return ESP_ERR_NO_MEM;
                }

                if (fread(apic_data, 1, frame_size, file) == frame_size) {
                    // 打印APIC帧的前几个字节用于调试
                    ESP_LOGI(TAG, "APIC data start: %02X %02X %02X %02X %02X %02X %02X %02X", 
                            apic_data[0], apic_data[1], apic_data[2], apic_data[3],
                            apic_data[4], apic_data[5], apic_data[6], apic_data[7]);
                    
                    // 查找实际的图片数据（跳过文本编码、MIME类型等）
                    unsigned char *img_start = NULL;
                    int img_size = 0;
                    
                    // 从第一个字节开始搜索图片签名
                    for (int i = 0; i < frame_size - 4; i++) {
                        // JPEG文件头: FF D8 FF
                        if (apic_data[i] == 0xFF && apic_data[i+1] == 0xD8 && apic_data[i+2] == 0xFF) {
                            img_start = apic_data + i;
                            img_size = frame_size - i;
                            ESP_LOGI(TAG, "Found JPEG image at offset %d, size %d", i, img_size);
                            break;
                        }
                        // PNG文件头: 89 50 4E 47
                        if (apic_data[i] == 0x89 && apic_data[i+1] == 0x50 && 
                            apic_data[i+2] == 0x4E && apic_data[i+3] == 0x47) {
                            img_start = apic_data + i;
                            img_size = frame_size - i;
                            ESP_LOGI(TAG, "Found PNG image at offset %d, size %d", i, img_size);
                            break;
                        }
                    }

                    if (img_start && img_size > 0) {
                        // 保存封面图片
                        char cover_path[256];
                        if (save_path) {
                            strncpy(cover_path, save_path, sizeof(cover_path) - 1);
                        } else {
                            snprintf(cover_path, sizeof(cover_path), "/sdcard/cover_%ld.jpg", 
                                   (long)xTaskGetTickCount());
                        }
                        cover_path[sizeof(cover_path) - 1] = '\0';

                        FILE *cover_file = fopen(cover_path, "wb");
                        if (cover_file) {
                            size_t written = fwrite(img_start, 1, img_size, cover_file);
                            fclose(cover_file);
                            
                            if (written == img_size) {
                                ESP_LOGI(TAG, "Cover image saved to: %s (%d bytes)", cover_path, img_size);
                                free(apic_data);
                                fclose(file);
                                return ESP_OK;
                            } else {
                                ESP_LOGE(TAG, "Failed to write cover image completely");
                            }
                        } else {
                            ESP_LOGE(TAG, "Failed to create cover file: %s", cover_path);
                        }
                    } else {
                        ESP_LOGW(TAG, "No valid image data found in APIC frame");
                    }
                }
                free(apic_data);
            } else {
                ESP_LOGW(TAG, "Invalid APIC frame size: %d", frame_size);
                // 跳过这个帧
                fseek(file, frame_size, SEEK_CUR);
                bytes_read += frame_size;
            }
            break;
        } else {
            // 跳过非APIC帧，但记录一些有用的帧
            if (memcmp(frame_header, "TIT2", 4) == 0) {
                ESP_LOGD(TAG, "Found title frame (TIT2)");
            } else if (memcmp(frame_header, "TPE1", 4) == 0) {
                ESP_LOGD(TAG, "Found artist frame (TPE1)");
            } else if (memcmp(frame_header, "TALB", 4) == 0) {
                ESP_LOGD(TAG, "Found album frame (TALB)");
            }
            
            if (frame_size > 0 && frame_size < tag_size && bytes_read + frame_size <= tag_size) {
                fseek(file, frame_size, SEEK_CUR);
                bytes_read += frame_size;
            } else {
                ESP_LOGW(TAG, "Invalid frame size %d at offset %d, breaking", frame_size, bytes_read);
                break; // 无效帧大小，退出
            }
        }
    }

    fclose(file);
    
    if (!found_apic) {
        ESP_LOGW(TAG, "No APIC frame found in file: %s (checked %d frames)", file_path, frame_count);
        return ESP_ERR_NOT_FOUND;
    }
    
    return ESP_FAIL;
}

// 新增API函数实现
esp_err_t music_player_extract_cover(music_player_handle_t handle, const char *file_path, const char *save_path) {
    if (!handle || !file_path) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    
    // 检查是否启用了封面提取功能
    if (!player->config.extract_cover) {
        ESP_LOGW(TAG, "Cover extraction is disabled");
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret = extract_mp3_cover_from_file(file_path, save_path);
    
    // 通知封面提取完成
    if (ret == ESP_OK && player->config.callback) {
        player->config.callback(MUSIC_PLAYER_EVENT_COVER_EXTRACTED, player->config.user_data);
    }
    
    return ret;
}

esp_err_t music_player_get_uac_status(music_player_handle_t handle, bool *is_connected) {
    if (!handle || !is_connected) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    
    // 获取UAC互斥锁
    if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        *is_connected = uac_is_device_connected();
        xSemaphoreGive(player->uac_mutex);
        return ESP_OK;
    }
    
    return ESP_ERR_TIMEOUT;
}

esp_err_t music_player_set_uac_hotplug(music_player_handle_t handle, bool enable) {
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    
    // 获取UAC互斥锁
    if (xSemaphoreTake(player->uac_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        player->uac_hotplug_enabled = enable;
        xSemaphoreGive(player->uac_mutex);
        
        ESP_LOGI(TAG, "UAC hotplug %s", enable ? "enabled" : "disabled");
        return ESP_OK;
    }
    
    return ESP_ERR_TIMEOUT;
}

esp_err_t music_player_get_output_type(music_player_handle_t handle, music_player_output_t *output_type) {
    if (!handle || !output_type) {
        return ESP_ERR_INVALID_ARG;
    }

    music_player_t *player = (music_player_t *)handle;
    
    // 获取状态互斥锁
    if (xSemaphoreTake(player->state_mutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
        *output_type = player->config.output_type;
        xSemaphoreGive(player->state_mutex);
        return ESP_OK;
    }
    
    return ESP_ERR_TIMEOUT;
}
