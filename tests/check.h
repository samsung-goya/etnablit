// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdio>
#include <cstdlib>
#include <ctime>

inline int failures;

#define CHECK(cond, ...)                                                     \
	do {                                                                 \
		if (!(cond) && failures++ < 20) {                            \
			printf("FAIL %s:%d: ", __func__, __LINE__);          \
			printf(__VA_ARGS__);                                 \
			printf("\n");                                        \
		}                                                            \
	} while (0)

inline double now()
{
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

// Arguments: [seconds per random test] [seed]
inline double test_setup(int argc, char **argv)
{
	unsigned seed = argc > 2 ? atoi(argv[2]) : time(nullptr);

	setvbuf(stdout, nullptr, _IOLBF, 0);
	printf("seed %u\n", seed);
	srand(seed);
	return argc > 1 ? atof(argv[1]) : 5;
}

inline int test_result()
{
	printf("%s (%d failures)\n", failures ? "FAILED" : "all passed", failures);
	return failures != 0;
}
