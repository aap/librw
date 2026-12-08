add_executable(vkbench WIN32
    main.cpp
)

target_link_libraries(vkbench
    PRIVATE
        librw::skeleton
        librw::librw
)

librw_platform_target(vkbench)
