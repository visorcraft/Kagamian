idf_component_register(SRCS "main.c" "display.c" "face_app.c" "audio.c" "camera.c"
                            "cmd_dispatch.c" "net_conn.c" "net_stream.c" "net_http.c"
                            "net_m23.c" "net_voice.c" "display_stream.c" "net_display.c"
                            "sd_storage.c" "media_player.c" "pack_storage.c"
                            "hw_expand.c" "scrapbook.c" "ruview_bridge.c" "battery.c" "ext_rtc.c"
                       INCLUDE_DIRS ""
                       EMBED_TXTFILES "web/index.html")
