add_executable(vktest WIN32
    main.cpp
)

target_link_libraries(vktest
    PRIVATE
        librw::skeleton
        librw::librw
)

librw_platform_target(vktest)
