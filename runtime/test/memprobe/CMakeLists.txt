# runtime/test/memprobe: Étape 1 de la fenêtre VA console (CVW).
#
# Projet autonome : il se construit à part et ne touche à aucun fichier de production.
#   cmake -S runtime/test/memprobe -B build/memprobe
#   cmake --build build/memprobe --config Release
#   ctest --test-dir build/memprobe -C Release -L cpu --output-on-failure
#
# - Tests CPU (C-01..C-14, D-01..D-10) : tous les OS, sans Windows ni Vulkan.
# - vk_memory_probe : Windows seulement (WIN32) ; en-têtes Vulkan et glslangValidator requis (VULKAN_SDK).
cmake_minimum_required(VERSION 3.21)
project(recity_memprobe LANGUAGES CXX)

# Autonome : jamais inclus par runtime/CMakeLists.txt (règle de non-modification du cahier).
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  message(FATAL_ERROR "runtime/test/memprobe se construit seul : cmake -S runtime/test/memprobe -B <build>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(MEMPROBE_GPU_TESTS "Ajoute à ctest un passage de vk_memory_probe sur le GPU courant (label gpu)" OFF)

enable_testing()

function(memprobe_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

# ---- Cœur sans plateforme : ConsoleVaWindow, decide_memory_plan, rapport JSON ---------------------------------
# En-têtes seulement. Aucune dépendance Windows ni Vulkan : c'est ce qui permet de les promouvoir vers runtime/src
# à l'Étape 2 sans les modifier.
add_library(memprobe_core INTERFACE)
target_include_directories(memprobe_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

# ---- Tests CPU ------------------------------------------------------------------------------------------------
add_executable(console_va_window_test tests/console_va_window_test.cpp)
target_link_libraries(console_va_window_test PRIVATE memprobe_core)
memprobe_warnings(console_va_window_test)
add_test(NAME console_va_window COMMAND console_va_window_test)            # C-01..C-14

add_executable(memory_plan_test tests/memory_plan_test.cpp)
target_link_libraries(memory_plan_test PRIVATE memprobe_core)
memprobe_warnings(memory_plan_test)
add_test(NAME memory_plan                                                   # D-01..D-10 + 3 propriétés
         COMMAND memory_plan_test --fixtures ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)

set_tests_properties(console_va_window memory_plan PROPERTIES LABELS cpu TIMEOUT 120)

# ---- vk_memory_probe (Windows) --------------------------------------------------------------------------------
if(WIN32)
  # En-têtes Vulkan seuls, comme le CI du runtime : vulkan-1.dll est chargé à l'exécution (VK_NO_PROTOTYPES), ce qui
  # marche aussi sous Wine (winevulkan). VULKAN_SDK peut pointer vers un SDK complet ou vers Vulkan-Headers.
  find_path(MEMPROBE_VULKAN_INCLUDE vulkan/vulkan.h
            HINTS "$ENV{VULKAN_SDK}/include" "$ENV{VULKAN_SDK}/Include")
  find_program(MEMPROBE_GLSLANG NAMES glslangValidator
               HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")

  if(MEMPROBE_VULKAN_INCLUDE AND MEMPROBE_GLSLANG)

  # Chaque shader devient un en-tête C (tableau uint32_t <nom>_spv) inclus par case_sparse.cpp et case_import.cpp.
  set(memprobe_spv_dir ${CMAKE_CURRENT_BINARY_DIR}/spv)
  set(memprobe_spv_headers)
  foreach(shader bda_read bda_write)
    set(out ${memprobe_spv_dir}/${shader}.spv.h)
    add_custom_command(
      OUTPUT ${out}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${memprobe_spv_dir}
      COMMAND ${MEMPROBE_GLSLANG} -V --target-env vulkan1.3 --vn ${shader}_spv
              -o ${out} ${CMAKE_CURRENT_SOURCE_DIR}/glsl/${shader}.comp
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/glsl/${shader}.comp
      VERBATIM)
    list(APPEND memprobe_spv_headers ${out})
  endforeach()
  add_custom_target(memprobe_shaders DEPENDS ${memprobe_spv_headers})

  add_executable(vk_memory_probe
    src/main.cpp
    src/child_runner.cpp
    src/vk_context.cpp
    src/case_capabilities.cpp   # P-01
    src/case_cpu_reserve.cpp    # P-02
    src/case_import.cpp         # P-03, P-04, P-04b, P-05, P-11, P-13, P-14
    src/case_sparse.cpp         # P-06..P-10
    src/case_images.cpp)        # P-12
  add_dependencies(vk_memory_probe memprobe_shaders)
  target_include_directories(vk_memory_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${memprobe_spv_dir}
                             ${MEMPROBE_VULKAN_INCLUDE})
  # VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2 sont résolus par GetProcAddress dans kernelbase.dll, comme le
  # fait shims/xmem.cpp ; shell32 pour CommandLineToArgvW. Aucune bibliothèque Vulkan à l'édition de liens.
  target_link_libraries(vk_memory_probe PRIVATE memprobe_core shell32)
  target_compile_definitions(vk_memory_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE VK_NO_PROTOTYPES)
  memprobe_warnings(vk_memory_probe)
  if(NOT MSVC)
    # -Wno-missing-field-initializers : l'idiome Vulkan VkXxx v{VK_STRUCTURE_TYPE_...} met le reste à zéro exprès.
    target_compile_options(vk_memory_probe PRIVATE -Wno-missing-field-initializers)
  endif()

  if(MEMPROBE_GPU_TESTS)
    # Un passage complet sur le GPU 0 ; le rapport va dans le dossier de build, jamais dans le dépôt.
    add_test(NAME vk_memory_probe_gpu0
             COMMAND vk_memory_probe --gpu 0 --runs 3 --out ${CMAKE_CURRENT_BINARY_DIR}/memprobe-gpu0.json)
    set_tests_properties(vk_memory_probe_gpu0 PROPERTIES LABELS gpu TIMEOUT 3600)
  endif()
  else()
    message(STATUS "vk_memory_probe skipped (vulkan/vulkan.h or glslangValidator not found); CPU tests only")
  endif()
endif()
