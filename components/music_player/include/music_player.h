#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "driver/i2s.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 音乐播放器句柄类型
 */
typedef void* music_player_handle_t;

/**
 * @brief 音乐播放器输出类型
 */
typedef enum {
    MUSIC_PLAYER_OUTPUT_I2S = 0,    ///< I2S输出
    MUSIC_PLAYER_OUTPUT_UAC = 1,    ///< USB音频类输出
} music_player_output_t;

/**
 * @brief 音乐播放器事件类型
 */
typedef enum {
    MUSIC_PLAYER_EVENT_STARTED = 0,        ///< 播放开始
    MUSIC_PLAYER_EVENT_FINISHED,           ///< 播放完成
    MUSIC_PLAYER_EVENT_STOPPED,            ///< 播放停止
    MUSIC_PLAYER_EVENT_PAUSED,             ///< 播放暂停
    MUSIC_PLAYER_EVENT_RESUMED,            ///< 播放恢复
    MUSIC_PLAYER_EVENT_TRACK_CHANGED,      ///< 曲目变更
    MUSIC_PLAYER_EVENT_OUTPUT_SWITCHED,    ///< 输出设备切换
    MUSIC_PLAYER_EVENT_UAC_CONNECTED,      ///< UAC设备连接
    MUSIC_PLAYER_EVENT_UAC_DISCONNECTED,   ///< UAC设备断开
    MUSIC_PLAYER_EVENT_COVER_EXTRACTED,    ///< 封面提取完成
} music_player_event_t;

/**
 * @brief 音乐播放器事件回调函数类型
 */
typedef void (*music_player_event_callback_t)(music_player_event_t event, void *user_data);

/**
 * @brief 音乐播放器配置结构体
 */
typedef struct {
    i2s_port_t i2s_port;                           ///< I2S端口号
    music_player_output_t output_type;             ///< 输出类型
    QueueHandle_t uac_queue;                       ///< UAC音频队列
    size_t input_buffer_size;                      ///< 输入缓冲区大小
    size_t output_buffer_size;                     ///< 输出缓冲区大小
    music_player_event_callback_t callback;        ///< 事件回调函数
    void *user_data;                               ///< 用户数据
    
    // 新增配置选项
    bool auto_switch_output;                       ///< 自动切换输出设备
    bool extract_cover;                            ///< 是否提取封面
    const char *cover_save_path;                   ///< 封面保存路径
} music_player_config_t;

/**
 * @brief 初始化音乐播放器
 * 
 * @param config 配置参数
 * @param handle 播放器句柄（输出参数）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_init(const music_player_config_t *config, music_player_handle_t *handle);

/**
 * @brief 反初始化音乐播放器
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_deinit(music_player_handle_t handle);

/**
 * @brief 播放音频文件
 * 
 * @param handle 播放器句柄
 * @param file_path 文件路径
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_play(music_player_handle_t handle, const char *file_path);

/**
 * @brief 播放音频文件列表
 * 
 * @param handle 播放器句柄
 * @param playlist 播放列表
 * @param playlist_count 播放列表数量
 * @param start_index 开始播放的索引
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_play_list(music_player_handle_t handle, const char **playlist, int playlist_count, int start_index);

/**
 * @brief 停止播放
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_stop(music_player_handle_t handle);

/**
 * @brief 暂停播放
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_pause(music_player_handle_t handle);

/**
 * @brief 恢复播放
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_resume(music_player_handle_t handle);

/**
 * @brief 播放上一首
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_prev(music_player_handle_t handle);

/**
 * @brief 播放下一首
 * 
 * @param handle 播放器句柄
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_next(music_player_handle_t handle);

/**
 * @brief 设置音量
 * 
 * @param handle 播放器句柄
 * @param volume 音量值（0.0 - 1.0）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_set_volume(music_player_handle_t handle, float volume);

/**
 * @brief 切换输出设备
 * 
 * @param handle 播放器句柄
 * @param output_type 输出类型
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_switch_output(music_player_handle_t handle, music_player_output_t output_type);

/**
 * @brief 获取播放状态
 * 
 * @param handle 播放器句柄
 * @param is_playing 是否正在播放（输出参数）
 * @param is_paused 是否暂停（输出参数）
 * @param current_track 当前曲目索引（输出参数）
 * @param total_tracks 总曲目数（输出参数）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_get_state(music_player_handle_t handle, bool *is_playing, bool *is_paused, int *current_track, int *total_tracks);

/**
 * @brief 扫描目录并播放音频文件
 * 
 * @param handle 播放器句柄
 * @param dir_path 目录路径
 * @param exts 支持的文件扩展名数组
 * @param ext_count 扩展名数量
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_scan_and_play_list(music_player_handle_t handle, const char *dir_path, const char **exts, int ext_count);

// 新增API函数

/**
 * @brief 从MP3文件提取封面并保存
 * 
 * @param handle 播放器句柄
 * @param file_path MP3文件路径
 * @param save_path 封面保存路径（可为NULL）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_extract_cover(music_player_handle_t handle, const char *file_path, const char *save_path);

/**
 * @brief 获取UAC设备连接状态
 * 
 * @param handle 播放器句柄
 * @param is_connected UAC连接状态（输出参数）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_get_uac_status(music_player_handle_t handle, bool *is_connected);

/**
 * @brief 设置UAC设备热插拔支持
 * 
 * @param handle 播放器句柄
 * @param enable 是否启用热插拔支持
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_set_uac_hotplug(music_player_handle_t handle, bool enable);

/**
 * @brief 获取当前输出类型
 * 
 * @param handle 播放器句柄
 * @param output_type 当前输出类型（输出参数）
 * @return esp_err_t 操作结果
 */
esp_err_t music_player_get_output_type(music_player_handle_t handle, music_player_output_t *output_type);

#ifdef __cplusplus
}
#endif
