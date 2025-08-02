idf_component_register(
                    SRCS "music_player.c" "audio_decoder.c" "usb_uac.c"
                    INCLUDE_DIRS "include"
                    REQUIRES esp_audio_codec driver usb usb_host_uac fatfs
                    )