target_sources(${PROJECT_TARGET}
    PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/app.c
        ${CMAKE_CURRENT_LIST_DIR}/Screens/home_screen.c
        ${CMAKE_CURRENT_LIST_DIR}/Services/mp3_player.c
        ${CMAKE_CURRENT_LIST_DIR}/Services/system_info.c
        ${CMAKE_SOURCE_DIR}/Middlewares/Third_Party/minimp3/minimp3_impl.c
)

target_include_directories(${PROJECT_TARGET}
    PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}
        ${CMAKE_CURRENT_LIST_DIR}/Screens
        ${CMAKE_CURRENT_LIST_DIR}/Services
        ${CMAKE_SOURCE_DIR}/Middlewares/Third_Party/minimp3
)

set_source_files_properties(
    ${CMAKE_SOURCE_DIR}/Middlewares/Third_Party/minimp3/minimp3_impl.c
    PROPERTIES
        COMPILE_OPTIONS "-Wno-shadow"
)
