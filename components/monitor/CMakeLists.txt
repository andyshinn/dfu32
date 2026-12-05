# The live BLE signal monitor (SPEC.md §10.4): one shared table fed by its own
# scan windows and by a job's target search, viewers with a 10 s grace, and the
# preemptible hold on the radio. The table logic is dfu32_core/ble_monitor.
idf_component_register(
    SRCS "src/monitor.cpp"
    INCLUDE_DIRS "include"
    REQUIRES dfu32_core
    PRIV_REQUIRES config dfu_ble job esp_timer heap
)
