/* mk_bz3_seed.c - pack a file into the bzip3 frame format the loader reads:
 * "BZ3v1", block size, then per block: compressed size, original size, data.
 * run.sh packs the accept cases with it, to compare a packed load with an
 * unpacked one; its output also serves as seed for the packed fuzz harness.
 * Block size 65 KiB: a file larger than that gets several blocks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <libbz3.h>
static void w32 (FILE *f, int32_t v) { uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite (b, 1, 4, f); }
int main (int ac, char *av[])
{
	int32_t bs = 65 * 1024, n, r;
	FILE *in, *out; struct bz3_state *st; uint8_t *buf;
	if (ac < 3) return (2);
	in = fopen (av[1], "rb"); out = fopen (av[2], "wb");
	if (!in || !out) return (1);
	st = bz3_new (bs); buf = malloc (bz3_bound (bs));
	fwrite ("BZ3v1", 1, 5, out); w32 (out, bs);
	while ((n = (int32_t) fread (buf, 1, bs, in)) > 0)
	{
		r = bz3_encode_block (st, buf, n);
		if (r < 0) return (1);
		w32 (out, r); w32 (out, n); fwrite (buf, 1, r, out);
	}
	fclose (out); return (0);
}
