idf_component_register(SRCS "main.c" "tts.c" "tts_dsp.c" "awa/awa_tts_glue.cpp" "awa/awa_g2p_glue.cpp"
                       EMBED_FILES "voice_16k.pcm" "awa/awa-voice-2kb.k2fn" "awa/awa-g2p-5kb.ag2u"
                       PRIV_REQUIRES bt nvs_flash esp_driver_uart esp_timer
                       INCLUDE_DIRS ".")
# The speech synthesizer is all floating-point inner loops: optimize it even in a debug build.
# Its sources are upstream code (awa-tts), compiled as is: keep their warnings out of the build.
set_source_files_properties(awa/awa_tts_glue.cpp awa/awa_g2p_glue.cpp
                            PROPERTIES COMPILE_OPTIONS "-O2;-w;-fno-exceptions;-fno-rtti")
