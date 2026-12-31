# Build host-side tests against the same engine and precision settings as upstream CTest.
add_custom_target(ctr_host_tests)
function(ctr_test name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE ../src)
    target_link_libraries(${name} PRIVATE rd_core)
    target_compile_options(${name} PRIVATE -UNDEBUG)
    if(RD_ENABLE_SANITIZERS)
        target_link_options(${name} PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME ${name} COMMAND ${name})
    add_dependencies(ctr_host_tests ${name})
endfunction()

ctr_test(ctr_runtime_tests runtime.cpp ../src/backend/ctr_backend.cpp
    ../src/backend/ctr_controls.cpp ../src/backend/ctr_save.cpp
    ../upstream/port/enhanced/src/enhanced_clock.cpp)
target_include_directories(ctr_runtime_tests PRIVATE stubs ../upstream/port/core/src
    ../upstream/port/enhanced/include)
ctr_test(ctr_audio_tests audio_stream.cpp)
ctr_test(ctr_renderer_tests renderer_texture.cpp)
ctr_test(ctr_skid_tests renderer_skid.cpp)
ctr_test(ctr_network_tests network.cpp ../src/backend/ctr_network_cfg.cpp
    ../src/backend/ctr_save.cpp)
target_include_directories(ctr_network_tests PRIVATE ../upstream/port/backends/headless)
target_link_libraries(ctr_network_tests PRIVATE rd_backend_headless)
ctr_test(ctr_storage_tests storage.cpp ../src/backend/ctr_save.cpp ../src/backend/ctr_profile.cpp
    ../src/backend/ctr_controls.cpp ../src/backend/ctr_vfs.cpp)
target_include_directories(ctr_storage_tests PRIVATE stubs)
target_link_options(ctr_storage_tests PRIVATE -Wl,--wrap=rename,--wrap=fclose)

add_executable(ctr_net_peer net_peer.cpp)
target_include_directories(ctr_net_peer PRIVATE ../upstream/port/backends/headless)
target_link_libraries(ctr_net_peer PRIVATE rd_core rd_backend_headless)
if(RD_ENABLE_SANITIZERS)
    target_link_options(ctr_net_peer PRIVATE -fsanitize=address,undefined)
endif()
add_dependencies(ctr_host_tests ctr_net_peer)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME ctr_storage_tools COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/storage_tools.py")
