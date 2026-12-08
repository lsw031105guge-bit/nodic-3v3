idf_component_register(SRCS "main.c" "ui_assets.c" "speaker.c"
                       INCLUDE_DIRS "." "../../common"
                       PRIV_REQUIRES esp_driver_i2s esp_driver_i2c
                       REQUIRES esp_lcd espressif__esp_lcd_co5300 esp_timer
                       EMBED_FILES "audio/connecting.pcm" "audio/connected.pcm" "idle_animation.bin")
