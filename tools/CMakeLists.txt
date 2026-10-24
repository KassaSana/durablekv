add_executable(durablekv_inspect inspect.cpp)
target_link_libraries(durablekv_inspect PRIVATE durablekv durablekv_warnings)
target_include_directories(durablekv_inspect PRIVATE ${PROJECT_SOURCE_DIR}/src
                                                     ${CMAKE_CURRENT_SOURCE_DIR})
