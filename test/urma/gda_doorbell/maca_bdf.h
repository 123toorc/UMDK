#ifndef GDA_MACA_BDF_H
#define GDA_MACA_BDF_H

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

/* Both test programs launch kernels on runtime device 0. Check the visible
 * device in the same process and runtime namespace as the kernel launch. */
static inline int check_gpu_bdf(void)
{
	const char *expected = getenv("GDA_EXPECT_BDF");
	char actual[32] = {0}, canonical[48];
	unsigned int domain, bus, slot, function;
	int end = 0;
	typedef int (*get_bdf_fn)(char *, int, int);
	get_bdf_fn get_bdf;

	if (!expected)
		return 0;
	get_bdf = (get_bdf_fn)dlsym(RTLD_DEFAULT, "mcDeviceGetPCIBusId");
	if (!get_bdf || get_bdf(actual, sizeof(actual), 0) != 0) {
		fprintf(stderr, "cannot query PCI BDF for MACA device 0\n");
		return -1;
	}
	if (sscanf(actual, "%x:%x:%x.%x%n", &domain, &bus, &slot, &function, &end) != 4) {
		domain = 0;
		if (sscanf(actual, "%x:%x.%x%n", &bus, &slot, &function, &end) != 3)
			end = 0;
	}
	if (!end || actual[end] || domain > 0xffff || bus > 0xff || slot > 31 || function > 7) {
		fprintf(stderr, "invalid MACA PCI BDF '%s'\n", actual);
		return -1;
	}
	snprintf(canonical, sizeof(canonical), "%04x:%02x:%02x.%x", domain, bus, slot, function);
	if (strcasecmp(canonical, expected) != 0) {
		fprintf(stderr, "MACA device 0 BDF '%s', expected '%s'\n", actual, expected);
		return -1;
	}
	return 0;
}

#endif
