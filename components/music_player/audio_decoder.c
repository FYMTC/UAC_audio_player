#include "audio_decoder.h"
#include "esp_log.h"
#include "esp_audio_dec.h"
#include "esp_audio_dec_default.h"
#include "esp_mp3_dec.h"
#include "esp_err.h"
static const char *TAG = "AudioDecoder";

esp_err_t audio_decoder_init(audio_decoder_t *decoder) {
    if (!decoder) {
        return ESP_ERR_INVALID_ARG;
    }
    
    // Register default decoders
    esp_err_t ret = esp_audio_dec_register_default();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register default decoders: %d", ret);
        return ret;
    }
    
    return ESP_OK;
}

esp_err_t audio_decoder_open(audio_decoder_t *decoder) {
    if (!decoder) {
        return ESP_ERR_INVALID_ARG;
    }
    
    // Determine decoder type based on file extension (simplified)
    // In a real implementation, you would detect the file type properly
    esp_audio_dec_cfg_t dec_cfg = {
        .type = ESP_AUDIO_TYPE_MP3,
        .cfg = NULL,
        .cfg_sz = 0,
    };
    
    esp_err_t ret = esp_audio_dec_open(&dec_cfg, &decoder->handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open decoder: %d", ret);
        return ret;
    }
    
    return ESP_OK;
}

esp_err_t audio_decoder_process(audio_decoder_t *decoder, esp_audio_dec_in_raw_t *raw, esp_audio_dec_out_frame_t *frame) {
    if (!decoder || !raw || !frame) {
        return ESP_ERR_INVALID_ARG;
    }
    
    esp_err_t ret = esp_audio_dec_process(decoder->handle, raw, frame);
    if (ret != ESP_OK) {
        if (ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            ESP_LOGE(TAG, "Decoding failed: %d", ret);
        }
        return ret;
    }
    
    // Update decoder info if needed
    esp_audio_dec_get_info(decoder->handle, &decoder->info);
    
    return ESP_OK;
}

esp_err_t audio_decoder_close(audio_decoder_t *decoder) {
    if (!decoder) {
        return ESP_ERR_INVALID_ARG;
    }
    
    if (decoder->handle) {
        esp_audio_dec_close(decoder->handle);
        decoder->handle = NULL;
    }
    
    return ESP_OK;
}

esp_err_t audio_decoder_deinit(audio_decoder_t *decoder) {
    if (!decoder) {
        return ESP_ERR_INVALID_ARG;
    }
    
    // Close decoder if open
    audio_decoder_close(decoder);
    
    // Unregister default decoders
    esp_audio_dec_unregister_default();
    
    return ESP_OK;
}