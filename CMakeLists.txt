if(CONFIG_ZMK_BLE_RADIO)
    target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/ble_radio.c)
endif()
