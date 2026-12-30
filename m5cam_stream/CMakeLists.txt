cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m5cam_stream)

# esphome/wireguard defaults WIREGUARD_MAX_SRC_IPS to 1, and slot 0 is consumed
# by the device's own /32 IP, causing all AllowedIPs entries to fail with ERR_MEM.
idf_component_get_property(wg_lib esphome__wireguard COMPONENT_LIB)
target_compile_definitions(${wg_lib} PUBLIC CONFIG_WIREGUARD_MAX_SRC_IPS=8)
