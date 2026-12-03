cmake_minimum_required(VERSION 3.20)
project(SAMPRecorder LANGUAGES C CXX)

cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/MinHook.git
    GIT_TAG v1.3.4
)
FetchContent_MakeAvailable(minhook)

add_library(SA-MP-Recorder SHARED src/recorder.cpp src/tsdc_capture.cpp)
target_compile_features(SA-MP-Recorder PRIVATE cxx_std_17)
target_compile_definitions(SA-MP-Recorder PRIVATE _WIN32_WINNT=0x0601)
target_link_libraries(SA-MP-Recorder PRIVATE minhook d3d9 mfplat mfreadwrite mfuuid ole32 uuid avrt)
set_target_properties(SA-MP-Recorder PROPERTIES
    OUTPUT_NAME "SA-MP-Recorder"
    PREFIX ""
    SUFFIX ".asi"
)
if(MSVC)
    target_compile_options(SA-MP-Recorder PRIVATE /W4 /EHsc /O2 /Oi /Gy /Gw)
    target_link_options(SA-MP-Recorder PRIVATE /OPT:REF /OPT:ICF)
endif()