idf_component_register(SRCS "app.cpp" "board.cpp" "storage.cpp" "network.cpp" "capture.cpp" "firmware.cpp" "adapter.cpp" "ble.c"
  INCLUDE_DIRS "." REQUIRES gateway app_update bootloader_support esp_partition esp_app_format esp_driver_twai esp_driver_gpio esp_driver_spi esp_timer esp_driver_usb_serial_jtag
  bt lwip esp_wifi esp_netif esp_event esp_https_server esp_http_server nvs_flash mbedtls esp_psram
  EMBED_TXTFILES "../web/index.html" "../examples/car-scanner/emu-black.csv" "../examples/corsa/project.json")
option(T2CAN_BENCH "Transmit isolated board loopback probes at startup" OFF)
if(T2CAN_BENCH)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE BENCH_TEST=1)
endif()
