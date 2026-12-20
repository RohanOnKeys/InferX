# Standalone build of the stage 3 harness. Needs HPX and a checkout of
# byekrang/llama.cpp at the pinned commit (ENGINE_SRC), which provides
# llama.cpp and the llama-hpx-engine library:
#   cmake -S experiments/03_llm_kv_cache -B <build dir> -G Ninja \
#     -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<hpx-install> \
#     -DENGINE_SRC=<fork checkout>
#   cmake --build <build dir> --target session_reference   # or session_handover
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

# session_handover and session_cluster need an engine with export_session and
# import_session (branch inferx-session-state of RohanOnKeys/llama.cpp);
# session_ranges needs export_range and the import calls (branch
# inferx-session-ranges). Build by target.
foreach(program session_reference session_handover session_cluster logit_gap
        session_ranges)
  add_executable(${program} ${program}.cpp)
  target_link_libraries(${program} PRIVATE llama-hpx-engine)
  target_compile_features(${program} PRIVATE cxx_std_20)
endforeach()

if(NOT TARGET HPX::supervision_dispatch_component)
  message(FATAL_ERROR "HPX must be built with HPX_WITH_SUPERVISION=ON")
endif()
target_link_libraries(session_cluster
  PRIVATE HPX::supervision_dispatch_component)
