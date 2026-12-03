# Dot Desktop as a component of Kode-watch OS: the desktop and stream from main/
# (copied here by tools/watch_sync.sh) plus ddesk.c, the glue to the OS.
idf_component_register(
    SRCS "ddesk.c" "desk.c" "gfx.c" "fonts_aa.c" "icons_aa.c" "fbshare.c" "jpeg_enc.c" "sw_jpeg.c" "stream.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    PRIV_REQUIRES esp_http_server esp_timer esp_hw_support freertos
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=format-truncation)
