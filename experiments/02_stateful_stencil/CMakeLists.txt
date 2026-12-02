# Standalone build of the stage 2 harness. Needs only HPX:
#   cmake -S experiments/02_stateful_stencil -B <build dir> -G Ninja \
#     -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=<hpx-install>
cmake_minimum_required(VERSION 3.19)
project(inferx_stage2 CXX)

find_package(HPX REQUIRED)
if(NOT HPX_WITH_SUPERVISION OR NOT TARGET HPX::supervision_dispatch_component)
  message(FATAL_ERROR "HPX must be built with HPX_WITH_SUPERVISION=ON")
endif()

add_executable(stateful_stencil stateful_stencil.cpp)
target_link_libraries(stateful_stencil
  PRIVATE HPX::hpx HPX::supervision_dispatch_component)
target_compile_features(stateful_stencil PRIVATE cxx_std_20)
