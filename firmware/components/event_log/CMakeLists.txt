if("${IDF_TARGET}" STREQUAL "linux")
    # The record format, the ring and the wire format are pure and
    # host-tested; the EEPROM, the HTTPS upload and NVS are not.
    idf_component_register(
        SRCS "log_record.c" "log_ring.c" "log_proto.c"
        INCLUDE_DIRS "include"
    )
else()
    idf_component_register(
        SRCS "log_record.c" "log_ring.c" "log_proto.c" "log_client.c"
        INCLUDE_DIRS "include"
        REQUIRES persist_store esp_http_client esp-tls mbedtls nvs_flash esp_timer
    )
endif()
