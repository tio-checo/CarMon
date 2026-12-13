# Compile the board and CAN backend directly from the main project.
# Do not pull in the tester, its RTL services, or other peripherals.
set(carmon_root "${CMAKE_CURRENT_LIST_DIR}/../../..")

idf_component_register(
    SRCS "ecu_sim.c" "ecu_sim_pid.c"
         "${carmon_root}/components/platform/esp32s3/board.c"
         "${carmon_root}/components/platform/esp32s3/can_twai.c"
         "${carmon_root}/components/communication/can_isotp.c"
    PRIV_INCLUDE_DIRS "${carmon_root}/components/platform/include"
                      "${carmon_root}/components/carmon/include"
                      "${carmon_root}/components/communication/include"
    PRIV_REQUIRES esp_driver_gpio esp_driver_twai esp_timer freertos)

# Allow the simulator to wake a logger that is listening without ACK.
target_compile_definitions(${COMPONENT_LIB} PRIVATE CAN_TWAI_SELF_TEST=1)
