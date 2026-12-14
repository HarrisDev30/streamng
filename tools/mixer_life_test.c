/* PC test of the mic mixer's whole life with noise removal: new, run with it
 * on, off and on again, free, three times, in a 1 MB thread like the PS5's
 * audio thread. Run it with MALLOC_PERTURB_ so fresh memory is garbage, as on
 * the console: v7.5-7.6.1 passed on a PC but crashed the PS5 at every stream
 * stop (rnnoise_model_free() on a model made from a buffer, see mic_mix.c).
 *
 *   R=third_party/rnnoise M=third_party/rnnoise-model
 *   cc -O2 -w -DUSE_WEIGHTS_FILE -Icommon -I$R/include -I$R/src -I$M \
 *     -DRNNOISE_MODEL="\"$PWD/$M/rnnoise_small.bin\"" tools/mixer_life_test.c common/mic_mix.c common/rnnoise_model.c \
 *     $R/src/denoise.c $R/src/rnn.c $R/src/pitch.c $R/src/kiss_fft.c $R/src/celt_lpc.c $R/src/nnet.c \
 *     $R/src/nnet_default.c $R/src/parse_lpcnet_weights.c $R/src/rnnoise_tables.c $M/rnnoise_data.c \
 *     -lm -lpthread -o mixer_life_test && MALLOC_PERTURB_=165 ./mixer_life_test
 */
#include "mic_mix.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
static void *run(void *a) {
  (void)a;
  for (int life = 0; life < 3; life++) {
    mic_mix_t *m = mic_mix_new();
    float g[2048], x[2048], out[4096];
    uint64_t c = 1000;
    for (int blk = 0; blk < 600; blk++) {
      if (blk == 200) mic_mix_set_noise_removal(m, 1);
      if (blk == 400) mic_mix_set_noise_removal(m, 0);
      if (blk == 500) mic_mix_set_noise_removal(m, 1);
      for (int i = 0; i < 1024; i++) {
        float s = 0.3f * sinf((blk * 1024 + i) * 0.03f);
        g[2 * i] = g[2 * i + 1] = s;
        x[2 * i] = x[2 * i + 1] = 0.4f * s + 0.05f * ((rand() % 2000) / 1000.0f - 1);
      }
      mic_mix_push_game(m, c, g, 1024);
      mic_mix_push_mix(m, c, x, 1024);
      c += 5120;
      mic_mix_pull(m, out, 1024);
    }
    mic_mix_stats_t st;
    mic_mix_stats(m, &st);
    printf("life %d: noise removal %d, load %.2f%%\n", life, st.noise_removal, st.ns_load);
    mic_mix_free(m);
  }
  return NULL;
}
int main(void) {
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, 1024 * 1024);
  pthread_t t;
  pthread_create(&t, &at, run, NULL);
  pthread_join(t, NULL);
  printf("PASSED\n");
  return 0;
}
