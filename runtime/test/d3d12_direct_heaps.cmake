# Native SM 6.6 is compiled from HLSL separately from the Xbox RDNA2 reference path.
find_program(RECITY_DXC dxc HINTS "$ENV{WindowsSdkVerBinPath}/x64")
if(RECITY_DXC)
  set(direct_staging "${triangle_dir}/direct-heaps")
  set(direct_outputs "${direct_staging}/spirv/ps_direct_heaps.spv"
                     "${direct_staging}/spirv/vs_root_triangle.spv"
                     "${direct_staging}/ps_direct_heaps.dxil" "${direct_staging}/vs_direct_heaps.dxil")
  add_custom_command(OUTPUT ${direct_outputs}
    COMMAND "${CMAKE_COMMAND}" -E env "LLVM_MC=${triangle_mc}" "PATH=${as_dir};${val_dir};$ENV{PATH}"
            "$<TARGET_FILE:Python3::Interpreter>" -I "${shader_dir}/build.py" "${direct_staging}"
            vs_root_triangle ps_direct_heaps
    COMMAND "${RECITY_DXC}" -T ps_6_6 -E main -Fo "${direct_staging}/ps_direct_heaps.dxil"
            "${shader_dir}/ps_direct_heaps.hlsl"
    COMMAND "${RECITY_DXC}" -T vs_6_6 -E vs_main -Fo "${direct_staging}/vs_direct_heaps.dxil"
            "${shader_dir}/ps_direct_heaps.hlsl"
    DEPENDS "${shader_dir}/ps_direct_heaps.hlsl" "${shader_dir}/ps_direct_heaps.asm"
            "${shader_dir}/vs_root_triangle.asm" "${shader_dir}/build.py" "${shader_dir}/compute_fixture.py"
            "${tool_dir}/mc_command.py" "${tool_dir}/rdna2spirv.py" "${tool_dir}/shader_ir.py" "${tool_dir}/spirv_stubs.py"
    COMMENT "Building SM 6.6 and translated direct heap indexing shaders" VERBATIM)
  target_sources(d3d12_triangle_test PRIVATE ${direct_outputs})
  add_test(NAME d3d12_direct_heaps COMMAND d3d12_triangle_test --direct-heaps "${direct_staging}")
  set_tests_properties(d3d12_direct_heaps PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()
