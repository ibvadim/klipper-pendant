idf_component_register(
    SRCS "pendant_ui.c" "ui_kit.c"
         "fonts/pendant_font_14.c" "fonts/pendant_font_16.c"
         "fonts/pendant_font_18.c" "fonts/pendant_font_22.c"
    INCLUDE_DIRS "include"
    REQUIRES lvgl esp_lvgl_port pendant_input board settings wifi_manager printer moonraker ota_update
)
