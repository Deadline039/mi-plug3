set(WEB_SRC_DIR "${CMAKE_SOURCE_DIR}/web")
set(WEB_GZ_DIR  "${CMAKE_CURRENT_BINARY_DIR}/web_gz")
set(WEB_FILES index.html style.css app.js)

set(WEB_GZ_OUTPUTS "")
foreach(f IN LISTS WEB_FILES)
    list(APPEND WEB_GZ_OUTPUTS "${WEB_GZ_DIR}/${f}.gz")
endforeach()

idf_component_register(
    SRCS "web_admin.c"
    INCLUDE_DIRS "include"
    REQUIRES board_io bl0942 wifi_portal homekit_bridge mqtt_bridge scheduler
    PRIV_REQUIRES esp_http_server app_update esp_timer nvs_flash mbedtls
    EMBED_FILES ${WEB_GZ_OUTPUTS}
)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    file(MAKE_DIRECTORY "${WEB_GZ_DIR}")
    find_program(GZIP_BIN gzip)
    if(NOT GZIP_BIN)
        message(FATAL_ERROR "gzip is required to compress web assets")
    endif()

    foreach(f IN LISTS WEB_FILES)
        set(SRC "${WEB_SRC_DIR}/${f}")
        set(DST "${WEB_GZ_DIR}/${f}.gz")
        add_custom_command(
            OUTPUT "${DST}"
            COMMAND "${GZIP_BIN}" -9 -n -c "${SRC}" > "${DST}"
            DEPENDS "${SRC}"
            COMMENT "Compressing web asset ${f} -> ${f}.gz"
            VERBATIM
        )
    endforeach()

    add_custom_target(web_assets_gz ALL DEPENDS ${WEB_GZ_OUTPUTS})
    add_dependencies(${COMPONENT_LIB} web_assets_gz)
endif()
