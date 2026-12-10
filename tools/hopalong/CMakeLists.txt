add_executable(hopalong WIN32
    main.cpp
    vfs.cpp
)

target_link_libraries(hopalong
    PRIVATE
        librw::skeleton
        librw::librw
)

librw_platform_target(hopalong)
