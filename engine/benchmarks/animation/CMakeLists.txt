cmake_minimum_required(VERSION 3.16)
project(ShinkouAnimationBenchmarks LANGUAGES CXX)

# Standalone CPU benchmark, independent of editor, renderer and third-party builds.
file(GLOB runtime_sources CONFIGURE_DEPENDS "../../src/animation/*.cpp")
add_executable(shinkou_animation_benchmarks AnimationBenchmarks.cpp ${runtime_sources})
target_compile_features(shinkou_animation_benchmarks PRIVATE cxx_std_17)
target_include_directories(shinkou_animation_benchmarks PRIVATE "../../include")
