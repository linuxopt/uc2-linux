include(FetchContent)
FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1)
FetchContent_MakeAvailable(Catch2)

# Tests link the staticlib built WITH the test-builders feature.
add_executable(test_uc2fs test_uc2fs.cpp)
target_link_libraries(test_uc2fs PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain)
uc2_warnings(test_uc2fs)
add_test(NAME test_uc2fs COMMAND test_uc2fs)

# Guest memory: the mem sources are compiled into the test (libuc2rt.so keeps
# them hidden), plus the log and the uc2_mem definition.
add_executable(test_memory test_memory.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_memory PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_memory PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_memory)
add_test(NAME test_memory COMMAND test_memory)

# Kernel export table, dispatch and indirect calls. ENABLE_EXPORTS so dladdr can
# see the f_deadbeef symbol the caller_name test defines.
# The repo root goes into a generated header as a raw string (the checkout path
# has spaces, commas and parentheses, which a -D would have to escape).
get_filename_component(UC2_REPO_ROOT_REAL ${UC2_REPO_ROOT} REALPATH)
file(WRITE ${CMAKE_BINARY_DIR}/gen/repo_root.h
     "#define UC2_REPO_ROOT_STR R\"uc2path(${UC2_REPO_ROOT_REAL})uc2path\"\n")
add_executable(test_dispatch test_dispatch.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_dispatch PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/gen)
target_link_libraries(test_dispatch PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
set_target_properties(test_dispatch PROPERTIES ENABLE_EXPORTS ON)
uc2_warnings(test_dispatch)
add_test(NAME test_dispatch COMMAND test_dispatch)

# Guest threads, the CPU token, IRQL and time. thread_guest.c is hand-written
# lifted-style guest code, compiled as C with the generated code's flags.
add_executable(test_threads test_threads.cpp thread_guest.c ${UC2RT_SOURCES_ABS})
target_include_directories(test_threads PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_threads PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
set_source_files_properties(thread_guest.c PROPERTIES
    COMPILE_OPTIONS "-std=c11;-fno-strict-aliasing;-fwrapv;-ffp-model=strict;-mno-red-zone")
uc2_warnings(test_threads)
add_test(NAME test_threads COMMAND test_threads)

# Dispatcher objects, waits, DPCs, handles and critical sections (Task 5);
# sync_guest.c is lifted-style guest code like thread_guest.c.
add_executable(test_sync test_sync.cpp sync_guest.c ${UC2RT_SOURCES_ABS})
target_include_directories(test_sync PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sync PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
set_source_files_properties(sync_guest.c PROPERTIES
    COMPILE_OPTIONS "-std=c11;-fno-strict-aliasing;-fwrapv;-ffp-model=strict;-mno-red-zone")
uc2_warnings(test_sync)
add_test(NAME test_sync COMMAND test_sync)

# NT file system over the disc, the override layer and the save drives (Task 6).
add_executable(test_fs test_fs.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_fs PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_fs PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_fs)
add_test(NAME test_fs COMMAND test_fs)

# uc2-run --info against a two-function stand-in for the generated game.
add_library(fake_game SHARED fake_game.c)
target_link_libraries(fake_game PRIVATE uc2rt)
target_compile_options(fake_game PRIVATE -std=c11 -Wall -Wextra -Werror)
target_include_directories(fake_game PRIVATE ${CMAKE_SOURCE_DIR}/include)
# Same stand-in with a wrong ABI value, and with no ABI symbol: both must be refused (exit 2).
foreach(variant badabi noabi)
  add_library(fake_game_${variant} SHARED fake_game.c)
  target_link_libraries(fake_game_${variant} PRIVATE uc2rt)
  target_compile_options(fake_game_${variant} PRIVATE -std=c11 -Wall -Wextra -Werror)
  target_include_directories(fake_game_${variant} PRIVATE ${CMAKE_SOURCE_DIR}/include)
endforeach()
target_compile_definitions(fake_game_badabi PRIVATE FAKE_ABI=99)
target_compile_definitions(fake_game_noabi PRIVATE FAKE_NO_ABI_SYMBOL)
# The runtime's ABI version, read from guest.h so a bump needs no edit here.
file(STRINGS ${CMAKE_SOURCE_DIR}/include/uc2rt/guest.h UC2_ABI_LINE REGEX "^#define UC2RT_ABI_VERSION ")
string(REGEX REPLACE "^#define UC2RT_ABI_VERSION ([0-9]+).*" "\\1" UC2_ABI "${UC2_ABI_LINE}")
add_test(NAME uc2_run_rejects_wrong_abi
         COMMAND sh -c "out=$($<TARGET_FILE:uc2-run> --game $<TARGET_FILE:fake_game_badabi> --info 2>&1); rc=$?; echo \"$out\"; [ $rc -eq 2 ] && echo \"$out\" | grep -q 'game library ABI 99 does not match runtime ABI ${UC2_ABI}; rebuild with scripts/build-game.sh'")
add_test(NAME uc2_run_rejects_missing_abi_symbol
         COMMAND sh -c "out=$($<TARGET_FILE:uc2-run> --game $<TARGET_FILE:fake_game_noabi> --info 2>&1); rc=$?; echo \"$out\"; [ $rc -eq 2 ] && echo \"$out\" | grep -q 'has no ABI version symbol'")

add_test(NAME uc2_run_info COMMAND uc2-run --game $<TARGET_FILE:fake_game> --info)
set_tests_properties(uc2_run_info PROPERTIES
    PASS_REGULAR_EXPRESSION "^functions=2 abi=${UC2_ABI}\n")
add_test(NAME uc2_run_needs_iso COMMAND uc2-run --game $<TARGET_FILE:fake_game>)
set_tests_properties(uc2_run_needs_iso PROPERTIES
    PASS_REGULAR_EXPRESSION "needs --iso PATH and --game PATH")
add_test(NAME uc2_run_bad_game COMMAND sh -c "$<TARGET_FILE:uc2-run> --game /nonexistent/x.so --info; [ $? -eq 2 ]")

# The renderer's translators (texture swizzle, vertex programs, combiners).
add_executable(test_gpu test_gpu.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_gpu PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_gpu PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_gpu)
add_test(NAME test_gpu COMMAND test_gpu)

# Input: binding names and the gamepad report layout.
add_executable(test_input test_input.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_input PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_input PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_input)
add_test(NAME test_input COMMAND test_input)

# The Bonus Pack's HasContent answers (hle/content.cpp).
add_executable(test_content test_content.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_content PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_content PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_content)
add_test(NAME test_content COMMAND test_content)

# Online play: relay wire format and the network card's rings (net/, hw/nic).
add_executable(test_net test_net.cpp ${UC2RT_SOURCES_ABS})
target_include_directories(test_net PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_net PRIVATE uc2fs_ffi_test uc2rt_deps Catch2::Catch2WithMain ${CMAKE_DL_LIBS})
uc2_warnings(test_net)
add_test(NAME test_net COMMAND test_net)
