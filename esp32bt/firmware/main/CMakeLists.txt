idf_component_register(SRCS "main.c"
                       EMBED_FILES "voice_16k.pcm"
                       PRIV_REQUIRES bt nvs_flash esp_driver_uart esp_timer
                       INCLUDE_DIRS ".")
