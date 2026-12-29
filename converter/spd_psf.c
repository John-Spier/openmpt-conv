/* PSF (PS1) input to a PS1 SPU dump: PSF SPU Player's converter
   (PSF-SPU-Player/source/src/spudump_convert.c, built here unchanged) in its
   single mode. The PSF plays in PSF SPU Player's core; its SPU register writes
   and SPU RAM become the dump, as psf2spudump writes it. Outside Windows,
   spd_compat stands in for the Windows headers of the converter's command
   line code, which is not used. */
#include "PSF-SPU-Player/source/src/spudump_convert.c"

#include "spd_psf.h"

int conv_psf_to_spd(const char *path, double tick_rate_hz, double length_seconds, unsigned char **out, size_t *size)
{
	SpdOptions options;
	SpdSource source;
	SpdSet set;
	SpdBuf file = {0};
	SpdSong *song;

	*out = NULL;
	*size = 0;
	memset(&options, 0, sizeof(options));
	options.mode = SPD_MODE_SINGLE;
	options.tick_rate_hz = tick_rate_hz;
	options.tick_rate_fp = (uint32_t)floor(tick_rate_hz * 65536.0 + 0.5);
	options.length_override = length_seconds > 0.0 ? length_seconds : -1.0;
	options.fade_override = -1.0;
	options.default_length = 180.0;
	options.default_fade = 10.0;
	options.loop_start = -1.0;
	options.quiet = 1;
	g_spd_quiet = 1;

	memset(&source, 0, sizeof(source));
	spd_copy(source.path, sizeof(source.path), path);
	song = (SpdSong *)spd_calloc(1u, sizeof(*song));
	if (!prepare_song(song, &source, &options)) {
		free(song);
		return 0;
	}
	if (!capture_song(song, &options)) {
		free_song(song);
		return 0;
	}
	memset(&set, 0, sizeof(set));
	set_add_song(&set, song);
	analyze_set(&set);
	build_song_file(&file, song, &set, options.tick_rate_fp, NULL, 0, 1);
	free_set(&set);
	*out = file.data;
	*size = file.size;
	return 1;
}

void conv_psf_spd_free(unsigned char *data) { free(data); }
