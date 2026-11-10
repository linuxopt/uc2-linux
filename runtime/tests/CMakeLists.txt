include(FetchContent)
FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1)
FetchContent_MakeAvailable(Catch2)

# Tests link the staticlib built WITH the test-builders feature.
add_executable(test_uc2fs test_uc2fs.cpp)
target_link_libraries(test_uc2fs PRIVATE uc2fs_ffi_test Catch2::Catch2WithMain)
uc2_warnings(test_uc2fs)
add_test(NAME test_uc2fs COMMAND test_uc2fs)

# uc2-run --info against a two-function stand-in for the generated game.
add_library(fake_game SHARED fake_game.c)
target_link_libraries(fake_game PRIVATE uc2rt)
target_compile_options(fake_game PRIVATE -std=c11 -Wall -Wextra -Werror)
target_include_directories(fake_game PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME uc2_run_info COMMAND uc2-run --game $<TARGET_FILE:fake_game> --info)
set_tests_properties(uc2_run_info PROPERTIES
    PASS_REGULAR_EXPRESSION "^functions=2 abi=2\n")
add_test(NAME uc2_run_not_implemented COMMAND uc2-run --game $<TARGET_FILE:fake_game>)
set_tests_properties(uc2_run_not_implemented PROPERTIES
    PASS_REGULAR_EXPRESSION "not implemented yet \\(Task 9\\)")
add_test(NAME uc2_run_bad_game COMMAND uc2-run --game /nonexistent/x.so --info)
set_tests_properties(uc2_run_bad_game PROPERTIES WILL_FAIL TRUE)
