# SSH console (SPEC.md §10.5). The sources compile to stubs without
# CONFIG_DFU32_SSH, so nothing references libssh on the 4 MB boards and none
# of it is linked there (the component is still fetched and compiled: the
# Component Manager's locks are per chip, and two profiles share each chip).
idf_component_register(
    SRCS "src/sshd.cpp" "src/sshd_vfs.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos
    # libssh and mdns come from idf_component.yml, which adds them as requirements.
    PRIV_REQUIRES api esp_app_format esp_netif esp_timer log lwip nvs_flash runlog vfs
)
