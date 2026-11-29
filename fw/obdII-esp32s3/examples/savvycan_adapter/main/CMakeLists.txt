# Reuse board, CAN and Wi-Fi implementations from the main CarMon project.
set(carmon_root "${CMAKE_CURRENT_LIST_DIR}/../../..")

idf_component_register(
    SRCS "adapter.c"
         "${carmon_root}/components/platform/esp32s3/board.c"
         "${carmon_root}/components/platform/esp32s3/can_twai.c"
         "${carmon_root}/components/communication/wifi.c"
         "${carmon_root}/components/communication/gvret.c"
    PRIV_INCLUDE_DIRS "${carmon_root}/components/platform/include"
                      "${carmon_root}/components/communication/include"
    PRIV_REQUIRES esp_driver_gpio esp_driver_twai esp_timer freertos
                  esp_wifi esp_event esp_netif nvs_flash lwip)

# Absorb short bursts while the dedicated receiver drains the ISR queue.
# Other applications keep the original queue size of 32 frames.
target_compile_definitions(${COMPONENT_LIB} PRIVATE CAN_TWAI_RX_QUEUE_SIZE=256)
