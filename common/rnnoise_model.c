/* The RNNoise model (third_party/rnnoise-model/rnnoise_small.bin, about 1.5 MB),
 * built into the payload so noise removal needs no extra file.
 * Build with -DRNNOISE_MODEL='"/absolute/path/to/rnnoise_small.bin"'. */
#ifndef RNNOISE_MODEL
#error "define RNNOISE_MODEL as the quoted path of rnnoise_small.bin"
#endif
__asm__(".section .rodata\n"
        ".balign 64\n"
        ".globl rnnoise_model_blob\n"
        ".type rnnoise_model_blob, @object\n"
        "rnnoise_model_blob:\n"
        ".incbin \"" RNNOISE_MODEL "\"\n"
        ".globl rnnoise_model_blob_end\n"
        "rnnoise_model_blob_end:\n"
        ".previous\n");
