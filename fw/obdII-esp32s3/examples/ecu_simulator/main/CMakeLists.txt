# Compile the board, CAN and Wi-Fi backends from the main project.
# Do not pull in the tester, its RTL services, or other peripherals.
set(carmon_root "${CMAKE_CURRENT_LIST_DIR}/../../..")

idf_component_register(
    SRCS "ecu_sim.c" "ecu_sim_pid.c" "ecu_sim_time.c" "gps_sim.c"
         "${carmon_root}/components/platform/esp32s3/board.c"
         "${carmon_root}/components/platform/esp32s3/can_twai.c"
         "${carmon_root}/components/communication/can_isotp.c"
         "${carmon_root}/components/communication/wifi.c"
    PRIV_INCLUDE_DIRS "${carmon_root}/components/platform/include"
                      "${carmon_root}/components/carmon/include"
                      "${carmon_root}/components/communication/include"
    PRIV_REQUIRES esp_driver_gpio esp_driver_twai esp_driver_uart
                  esp_timer freertos
                  esp_wifi esp_event esp_netif nvs_flash lwip)

# Allow the simulator to wake a logger that is listening without ACK.
target_compile_definitions(${COMPONENT_LIB} PRIVATE CAN_TWAI_SELF_TEST=1)
