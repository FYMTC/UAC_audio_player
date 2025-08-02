idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "." 
    REQUIRES music_player fatfs driver nvs_flash sdmmc
)