#pragma once

#include "esp_audio_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_err.h"
// 添加ID3标签相关定义
#define ID3_HEADER_SIZE 10
#define ID3_FOOTER_SIZE 10
#define MAX_ID3V2_SIZE (10 * 1024) // 最大ID3v2标签大小设为10KB
typedef enum {
    AUDIO_DECODER_MP3,
    AUDIO_DECODER_AAC,
    AUDIO_DECODER_WAV,
    AUDIO_DECODER_FLAC,
    // Add other supported formats
} audio_decoder_type_t;

typedef struct {
    audio_decoder_type_t type;
    esp_audio_dec_handle_t handle;
    esp_audio_dec_info_t info;
} audio_decoder_t;

esp_err_t audio_decoder_init(audio_decoder_t *decoder);
esp_err_t audio_decoder_open(audio_decoder_t *decoder);
esp_err_t audio_decoder_process(audio_decoder_t *decoder, esp_audio_dec_in_raw_t *raw, esp_audio_dec_out_frame_t *frame);
esp_err_t audio_decoder_close(audio_decoder_t *decoder);
esp_err_t audio_decoder_deinit(audio_decoder_t *decoder);