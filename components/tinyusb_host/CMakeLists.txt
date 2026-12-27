idf_component_register(
    SRCS
        "src/tusb.c"
        "src/common/tusb_fifo.c"
        "src/host/usbh.c"
        "src/host/hub.c"
        "src/class/hid/hid_host.c"
        "src/class/cdc/cdc_host.c"
        "src/portable/synopsys/dwc2/dwc2_common.c"
        "src/portable/synopsys/dwc2/hcd_dwc2.c"
    INCLUDE_DIRS
        "include"
        "src"
    REQUIRES
        freertos
        esp_hw_support
        esp_mm
        usb
        soc
        hal
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-format
    -Wno-unused-function
    -Wno-unused-variable
    -Wno-missing-field-initializers
)
