#pragma once
/* PSF (PS1) input to a PS1 SPU dump with PSF SPU Player's converter. */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Plays the PSF for length_seconds (0: its length tag, else 3 minutes, and
   its fade) and returns the dump in *out (free it with conv_psf_spd_free).
   Returns 0 if the file is not a PS1 PSF or does not play. */
int conv_psf_to_spd(const char *path, double tick_rate_hz, double length_seconds, unsigned char **out, size_t *size);
void conv_psf_spd_free(unsigned char *data);
#ifdef __cplusplus
}
#endif
