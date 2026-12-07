add_executable(model3d WIN32
    main.cpp
)

target_link_libraries(model3d
    PRIVATE
        librw::skeleton
        librw::librw
)

librw_platform_target(model3d)
