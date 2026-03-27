cmake_minimum_required(VERSION 3.15)
project(bloodborne_mouse LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# --- The DLL that gets injected into shadPS4 ---
add_library(bloodborne_mouse SHARED src/main.cpp)

set_target_properties(bloodborne_mouse PROPERTIES
    OUTPUT_NAME "BBMouseAndFOV"
    PREFIX ""
    SUFFIX ".dll"
)

# --- The injector EXE ---
add_executable(injector src/injector.cpp)

set_target_properties(injector PROPERTIES
    OUTPUT_NAME "BBMouseInjector"
)

# Make sure both end up in the same output directory
set_target_properties(bloodborne_mouse injector PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
