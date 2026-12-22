// SPDX-License-Identifier: GPL-2.0-or-later
// Prints what the 2D engine can do.
#include <cstdio>
#include <cstring>

#include "etnablit.h"
#include "regs/common.xml.h"

int main(int argc, char **argv)
{
	etnablit *eb;
	int ret = etnablit_open(argc > 1 ? argv[1] : nullptr, &eb);
	if (ret) {
		fprintf(stderr, "cannot open a GPU with a usable 2D engine: %s\n", strerror(-ret));
		return 1;
	}

	const etnablit_caps *c = etnablit_get_caps(eb);
	printf("GC%x rev %04x, buffers up to %ux%u, pitch in steps of %u bytes\n", c->model,
	       c->revision, c->max_size, c->max_size, c->pitch_align);

	static const struct {
		const char *name;
		int word;
		uint32_t bit;
	} features[] = {
#define F(word, name) {#name, word, name}
		F(0, chipFeatures_PIPE_2D),
		F(0, chipFeatures_PIPE_3D),
		F(1, chipMinorFeatures0_2DPE20),
		F(0, chipFeatures_YUV420_SCALER),
		F(0, chipFeatures_FAST_SCALER),
		F(1, chipMinorFeatures0_2D_A8_TARGET),
#undef F
	};
	for (auto &f : features)
		printf("  %-34s %s\n", f.name, c->features[f.word] & f.bit ? "yes" : "no");
	printf("  raw:");
	for (uint32_t w : c->features)
		printf(" %08x", w);
	printf("\n");
	etnablit_close(eb);
}
