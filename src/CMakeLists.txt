idf_component_register(
    SRCS "main.c" "board.c" "display.c" "audio.c" "adpcm.c" "synth.c" "sounds.c" "leds.c" "sense.c" "config.c" "ble.c" "mesh.c" "diag.c" "tlog.c" "stats.c" "scan.c" "ftm.c" "slog.c" "update.c"
    INCLUDE_DIRS ".")
# main.c keeps each panic's PC for the wake log: IDF's panic handler is wrapped (__wrap_esp_panic_handler).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
