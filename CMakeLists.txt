cmake_minimum_required(VERSION 3.22)
project(nfs3ps1 C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_EXTENSIONS ON)

# the disc image's format
set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
set(WITH_LZMA_ASM OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
add_subdirectory(third_party/libchdr EXCLUDE_FROM_ALL)

add_compile_options(-Wall -Wno-unused-label -Wno-unused-but-set-variable -Wno-self-assign -Wno-tautological-compare -fno-strict-aliasing -fwrapv)
# The checks stop at an address that is no memory and no device. PSX_FAST: the PC's program without that, as the phone has it.
if(NOT ANDROID AND NOT PSX_FAST)
    add_compile_definitions(PSX_STRICT)
endif()
# Within a library its own functions and variables are reached directly, not by a table for the case that another library has them too. Not hidden: the
# log of a crash takes the functions' names from there (journal.cpp).
if(ANDROID)
    add_compile_options(-fvisibility=protected)
endif()
include_directories(runtime third_party/libchdr/deps/miniz-3.1.2)

# the game's code, made by tools/recomp/gen.py
file(GLOB GAME_CODE CONFIGURE_DEPENDS work/gen/*.cpp)
add_library(game STATIC ${GAME_CODE} runtime/psx.cpp runtime/gte.cpp)
target_include_directories(game PUBLIC work/gen)
# The other editions of the game, each a program of its own. One that has not been made (python build.py gen) is left out.
set(EDITIONS)
foreach(e europe japan)
    file(GLOB CODE CONFIGURE_DEPENDS work/gen_${e}/*.cpp)
    if(CODE)
        list(APPEND EDITIONS ${e})
        string(TOUPPER ${e} E)
        add_compile_definitions(WITH_${E})          # for runtime/edition.cpp
        add_library(game_${e} STATIC ${CODE} runtime/psx.cpp runtime/gte.cpp)
        target_include_directories(game_${e} PUBLIC work/gen_${e})
    endif()
endforeach()

# the port around it, without a screen
set(PORT_CODE runtime/boot.cpp runtime/bios.cpp runtime/memcard.cpp runtime/events.cpp runtime/native_system.cpp runtime/native_gpu.cpp runtime/native_disc.cpp runtime/native_movie.cpp runtime/movie.cpp
    runtime/native_world.cpp runtime/native_road.cpp runtime/native_fine.cpp
    runtime/gpu.cpp runtime/gpu_queue.cpp runtime/redraw.cpp runtime/disc.cpp runtime/edition.cpp runtime/spu.cpp)

if(ANDROID)
    # The port itself is only built within the application (android/app/jni), which brings SDL.
    if(TARGET SDL3::SDL3)
        add_library(main SHARED runtime/android_main.cpp runtime/journal.cpp runtime/gpu_gles.cpp runtime/gpu_gles2.cpp ${PORT_CODE})
        target_link_libraries(main PRIVATE game chdr-static SDL3::SDL3 GLESv3 EGL log dl -Wl,--no-undefined)
        foreach(e ${EDITIONS})
            add_library(main_${e} SHARED runtime/android_main.cpp runtime/journal.cpp runtime/gpu_gles.cpp runtime/gpu_gles2.cpp ${PORT_CODE})
            target_link_libraries(main_${e} PRIVATE game_${e} chdr-static SDL3::SDL3 GLESv3 EGL log dl -Wl,--no-undefined)
        endforeach()
        # what the launcher needs to know an image by
        add_library(image SHARED runtime/image_jni.cpp runtime/disc.cpp runtime/edition.cpp)
        target_link_libraries(image PRIVATE chdr-static -Wl,--no-undefined)
    endif()
    # The phone's drawing against the program's own, tests/gpu_compare.cpp
    add_executable(gpu_compare EXCLUDE_FROM_ALL tests/gpu_compare.cpp runtime/gpu.cpp runtime/gpu_queue.cpp runtime/redraw.cpp runtime/gpu_gles.cpp runtime/gpu_gles2.cpp runtime/gte.cpp tools/headless/gpu_soft.cpp)
    target_include_directories(gpu_compare PRIVATE tools/headless)
    target_link_options(gpu_compare PRIVATE -static-libstdc++)
    target_link_libraries(gpu_compare PRIVATE EGL GLESv3 log)
    add_executable(journal_run EXCLUDE_FROM_ALL tests/journal_run.cpp runtime/journal.cpp)
    target_link_options(journal_run PRIVATE -static-libstdc++)
    target_link_libraries(journal_run PRIVATE log dl)
else()
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    add_executable(gte_run tests/gte_run.cpp runtime/gte.cpp)
    add_executable(events_run tests/events_run.cpp runtime/events.cpp)
    target_include_directories(events_run PRIVATE work/gen)
    add_executable(pace_run tests/pace_run.cpp)
    add_executable(queue_run tests/queue_run.cpp runtime/gpu_queue.cpp runtime/redraw.cpp)
    add_executable(sound_run tests/sound_run.cpp)
    add_executable(journal_run tests/journal_run.cpp runtime/journal.cpp)
    add_executable(spu_run tests/spu_run.cpp runtime/spu.cpp)
    add_executable(movie_run tests/movie_run.cpp runtime/movie.cpp)
    add_executable(headless tools/headless/main.cpp tools/headless/gpu_soft.cpp ${PORT_CODE})
    target_link_libraries(headless PRIVATE game chdr-static dbghelp winmm)
    target_link_options(headless PRIVATE -Wl,/debug)          # names for its command "where"
    foreach(e ${EDITIONS})
        add_executable(headless_${e} tools/headless/main.cpp tools/headless/gpu_soft.cpp ${PORT_CODE})
        target_link_libraries(headless_${e} PRIVATE game_${e} chdr-static dbghelp winmm)
        target_link_options(headless_${e} PRIVATE -Wl,/debug)
        add_executable(difftest_${e} tests/difftest.cpp)
        target_link_libraries(difftest_${e} PRIVATE game_${e})
    endforeach()
    add_executable(difftest tests/difftest.cpp)
    target_include_directories(difftest PRIVATE work/gen)
    target_link_libraries(difftest PRIVATE game)
    file(GLOB SYNTH_CODE CONFIGURE_DEPENDS work/synth/*.cpp)
    if(SYNTH_CODE)
        add_executable(synthtest tests/difftest.cpp ${SYNTH_CODE} runtime/psx.cpp runtime/gte.cpp)
        target_include_directories(synthtest PRIVATE work/synth)
    endif()
endif()
