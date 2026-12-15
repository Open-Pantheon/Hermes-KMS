// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>

#include "../tools/hermes_mode.h"

int main(void)
{
	static const struct {
		const char *mode;
		uint32_t millihz; /* zero means invalid */
	} cases[] = {
		{ "854x480@60", 60000 },
		{ "854x480@60.000", 60000 },
		{ "854x480@59.9", 59900 },
		{ "854x480@59.94", 59940 },
		{ "854x480@59.940", 59940 },
		{ "854x480@60.001", 60001 },
		{ "854x480@24000/1001", 23976 },
		{ "854x480@30000/1001", 29970 },
		{ "854x480@60000/1001", 59940 },
		{ "854x480@120000/1001", 119880 },
		{ "854x480@144000/1001", 143856 },
		{ "854x480@4/3", 1333 },
		{ "854x480@5/3", 1667 },
		{ "854x480@4294967295/4294967295", 1000 },
		{ "854x480@0", 0 },
		{ "854x480@0.999", 0 },
		{ "854x480@1/2", 0 },
		{ "854x480@60.", 0 },
		{ "854x480@60.0001", 0 },
		{ "854x480@60/0", 0 },
		{ "854x480@60/-1", 0 },
		{ "854x480@60/1.5", 0 },
		{ "854x480@60Hz", 0 },
		{ "854x480@4294967.296", 0 },
		{ "854x480@4294967296", 0 },
		{ "4294968150x480@60", 0 },
		{ "854x0@60", 0 },
		{ "854x480", 0 },
	};

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint32_t width, height, rate;
		bool valid = hermes_parse_mode(cases[i].mode, &width, &height, &rate);

		if (valid != (cases[i].millihz != 0) ||
		    (valid && (width != 854 || height != 480 || rate != cases[i].millihz))) {
			fprintf(stderr, "unexpected mode parser result for %s\n", cases[i].mode);
			return 1;
		}
	}
	puts("mode parser: PASS");
	return 0;
}
