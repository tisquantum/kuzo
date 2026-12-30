#include "MiniTest.h"
#include <cstdlib>
#include <iostream>
#if defined(_WIN32)
#include <stdlib.h>
#endif

void register_code_generator_tests();
void register_r5900_decoder_tests();
void register_elf_analyzer_tests();
void register_pad_input_tests();
void register_ps2_runtime_io_tests();
void register_ps2_runtime_kernel_tests();
void register_ps2_runtime_interrupt_tests();
void register_ps2_memory_tests();
void register_ps2_vu1_tests();
void register_ps2_vu_tests();
void register_ps2_gs_tests();
void register_ps2_iop_tests();
void register_ps2_sound_tests();
void register_ps2_game_build_tests();
void register_ps2_update_tests();
void register_ps2_sif_rpc_tests();
void register_ps2_sif_dma_tests();
void register_ps2_recompiler_tests();
void register_ps2_runtime_expansion_tests();
void register_ps2_float_semantics_tests();
void reset_ps2_test_function_table();

int main()
{
    // The tests look at memory right after a call, so everything runs on the
    // calling thread, on the software renderer, with the GS's own texture cache.
    for (const char *name : {"PS2X_GS_GPU", "PS2X_GS_THREAD", "PS2X_GS_PIPELINE", "PS2X_ASYNC_XFER", "PS2X_VU_THREAD", "PS2X_GS_LINEAR"})
    {
#if defined(_WIN32)
        _putenv_s(name, "0");
#else
        setenv(name, "0", 1);
#endif
    }
    MiniTest::BeforeEach(reset_ps2_test_function_table);

    register_code_generator_tests();
    register_r5900_decoder_tests();
    register_elf_analyzer_tests();
    register_pad_input_tests();
    register_ps2_runtime_io_tests();
    register_ps2_runtime_kernel_tests();
    register_ps2_runtime_interrupt_tests();
    register_ps2_memory_tests();
    register_ps2_vu1_tests();
    register_ps2_vu_tests();
    register_ps2_gs_tests();
    register_ps2_iop_tests();
    register_ps2_sound_tests();
    register_ps2_game_build_tests();
    register_ps2_update_tests();
    register_ps2_sif_rpc_tests();
    register_ps2_sif_dma_tests();
    register_ps2_recompiler_tests();
    register_ps2_runtime_expansion_tests();
    register_ps2_float_semantics_tests();
    int res = MiniTest::Run();
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(res);
}
