function(litrity_configure_thread_sanitizer)
    if(NOT LITRITY_ENABLE_TSAN)
        return()
    endif()
    if(LITRITY_ENABLE_ASAN OR LITRITY_BUILD_FUZZERS)
        message(FATAL_ERROR "ThreadSanitizer requires a separate build without AddressSanitizer or libFuzzer")
    endif()
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=thread -g")
    set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
    check_cxx_source_compiles("
        #include <thread>
        int main()
        {
            std::thread worker([]
            {
            });
            worker.join();
        }
    " LITRITY_THREAD_SANITIZER_AVAILABLE)
    cmake_pop_check_state()
    if(NOT LITRITY_THREAD_SANITIZER_AVAILABLE)
        message(FATAL_ERROR "Selected compiler cannot compile and link the ThreadSanitizer runtime")
    endif()
    add_compile_options(-fsanitize=thread -g -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endfunction()
