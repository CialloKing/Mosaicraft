add_executable(mosaicraft
    main.cpp
)
target_compile_definitions(mosaicraft PRIVATE
    $<$<BOOL:${MOSAICRAFT_CUDA}>:MOSAICRAFT_CUDA>
)
target_link_libraries(mosaicraft PRIVATE
    Mosaicraft::Core
)
