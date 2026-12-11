// BO churn that holds memory: each cycle creates N system-memory BOs of S MiB, keeps them
// for a second, then frees them. With N*S above the TTM pool size most pages come from
// the page allocator, so 2 MiB (order 9) TTM allocations run under whatever pressure and
// fragmentation the machine has. Prints the create-latency distribution.
//   gcc -O2 -o bo-hold bo-hold.c && ./bo-hold <seconds> [N=96] [MiB=8]
#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/xe_drm.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	double dur = argc > 1 ? atof(argv[1]) : 60;
	unsigned n = argc > 2 ? atoi(argv[2]) : 96;
	unsigned mib = argc > 3 ? atoi(argv[3]) : 8;
	int fd = open("/dev/dri/renderD128", O_RDWR);
	if (fd < 0) { perror("open"); return 1; }
	unsigned cap = 1 << 20, cnt = 0, cycles = 0, fails = 0;
	double *lat = malloc(cap * sizeof(*lat));
	unsigned *h = malloc(n * sizeof(*h));
	double end = now() + dur;
	while (now() < end) {
		unsigned got = 0;
		for (unsigned i = 0; i < n; i++) {
			struct drm_xe_gem_create c = {
				.size = (unsigned long long)mib << 20,
				.placement = 1,
				.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB,
			};
			double a = now();
			if (ioctl(fd, DRM_IOCTL_XE_GEM_CREATE, &c)) { fails++; continue; }
			if (cnt < cap) lat[cnt++] = (now() - a) * 1e3;
			h[got++] = c.handle;
		}
		usleep(1000000);
		for (unsigned i = 0; i < got; i++) {
			struct drm_gem_close g = { .handle = h[i] };
			ioctl(fd, DRM_IOCTL_GEM_CLOSE, &g);
		}
		cycles++;
		usleep(500000);
	}
	qsort(lat, cnt, sizeof(*lat), cmp);
	double sum = 0; unsigned over5 = 0;
	for (unsigned i = 0; i < cnt; i++) { sum += lat[i]; over5 += lat[i] > 5; }
	printf("bo-hold: %u cycles x %u x %u MiB, %u creates, %u failed\n", cycles, n, mib, cnt, fails);
	if (cnt)
		printf("create ms: avg %.3f p50 %.3f p90 %.3f p99 %.3f max %.3f  >5ms %u  (%.1f us/MiB avg)\n",
		       sum / cnt, lat[cnt / 2], lat[cnt * 9 / 10], lat[cnt * 99 / 100], lat[cnt - 1],
		       over5, sum / cnt / mib * 1e3);
	return 0;
}
