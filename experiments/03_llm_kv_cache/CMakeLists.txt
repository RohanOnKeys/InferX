# Standalone build of the stage 3 harness. Needs HPX and a checkout of
# byekrang/llama.cpp at the pinned commit (ENGINE_SRC), which provides
# llama.cpp and the llama-hpx-engine library:
#   cmake -S experiments/03_llm_kv_cache -B <build dir> -G Ninja \
#     -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<hpx-install> \
#     -DENGINE_SRC=<fork checkout>
#   cmake --build <build dir> --target session_reference
cmake_minimum_required(VERSION 3.19)
project(inferx_stage3 C CXX)

set(ENGINE_SRC "" CACHE PATH "checkout of byekrang/llama.cpp")
if(NOT EXISTS "${ENGINE_SRC}/tools/hpx-continuous-batch-gate/engine.h")
  message(FATAL_ERROR "ENGINE_SRC must point to a byekrang/llama.cpp checkout")
endif()

find_package(HPX REQUIRED)
find_package(Threads REQUIRED)

# llama.cpp's own thread pool in place of OpenMP: the harness sets its cores.
set(GGML_OPENMP OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)
add_subdirectory(${ENGINE_SRC} llama EXCLUDE_FROM_ALL)
add_subdirectory(${ENGINE_SRC}/tools/hpx-continuous-batch-gate engine EXCLUDE_FROM_ALL)

add_executable(session_reference session_reference.cpp)
target_link_libraries(session_reference PRIVATE llama-hpx-engine)
target_compile_features(session_reference PRIVATE cxx_std_20)
