/*
 * mem_test: memory pressure for the swap (boot-arg memtest=MB; nothing without it).
 *
 * Started from the job list in the background (darwin/userland/root26-darwin.sh). After memtest_wait seconds (default 60,
 * the boot settled) it maps MB megabytes in 64 MB pieces and fills every page with words that do not compress (a hash of
 * the page's number and the word's place), so the compressor cannot make room by compressing them and, with the swap on
 * (swap_mb), has to write segments out to /private/var/vm. It says vm.swapusage as it goes, holds the memory for
 * memtest_hold seconds (default 60), then reads every page back and checks every word: a page that comes back from the
 * swap different is counted and the first few are named. Then it lets the memory go and says the swap's state again.
 *
 *   memtest=MB          how much (0 or absent: nothing)
 *   memtest_wait=S      seconds before it starts (default 60)
 *   memtest_hold=S      seconds it holds the memory before checking (default 60)
 *
 * Lines: "mem_test: ..." on the console. A process killed by jetsam for its size says nothing more: the kernel's log
 * says why.
 */
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

#define PIECE_MB        64u
#define PAGE_BYTES      16384u
#define WORDS           (PAGE_BYTES / sizeof(uint64_t))
#define MOST_PIECES     256u     /* 16 GB: more than this phone has, whatever is asked */

static unsigned
boot_arg(const char *name, unsigned fallback)
{
	char args[1024], key[64];
	size_t size = sizeof(args) - 1;
	char *at;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return fallback;
	}
	args[size < sizeof(args) ? size : sizeof(args) - 1] = 0;
	snprintf(key, sizeof(key), "%s=", name);
	for (at = strstr(args, key); at != NULL; at = strstr(at + 1, key)) {
		if (at == args || at[-1] == ' ') {
			return (unsigned)strtoul(at + strlen(key), NULL, 0);
		}
	}
	return fallback;
}

/* the word at place W of page P: splitmix64 of the two, which no compressor shrinks */
static inline uint64_t
word(uint64_t page, uint64_t w)
{
	uint64_t z = page * 0x9e3779b97f4a7c15ull + w * 0xbf58476d1ce4e5b9ull + 0x94d049bb133111ebull;

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

static void
say_swap(const char *when)
{
	struct xsw_usage usage;
	size_t size = sizeof(usage);
	int active = -1;
	size_t isize = sizeof(active);

	(void)sysctlbyname("vm.compressor.config.swap_active", &active, &isize, NULL, 0);
	if (sysctlbyname("vm.swapusage", &usage, &size, NULL, 0) == 0) {
		printf("mem_test: %s: swap active %d, total %llu MB, used %llu MB, free %llu MB\n", when, active,
		    (unsigned long long)(usage.xsu_total >> 20), (unsigned long long)(usage.xsu_used >> 20),
		    (unsigned long long)(usage.xsu_avail >> 20));
	} else {
		printf("mem_test: %s: swap active %d, vm.swapusage not readable\n", when, active);
	}
	fflush(stdout);
}

int
main(void)
{
	unsigned mb = boot_arg("memtest", 0), wait_s = boot_arg("memtest_wait", 60), hold_s = boot_arg("memtest_hold", 60);
	unsigned pieces = (mb + PIECE_MB - 1) / PIECE_MB, mapped = 0;
	uint64_t *piece[MOST_PIECES];
	uint64_t pages_per_piece = (uint64_t)PIECE_MB * 1024 * 1024 / PAGE_BYTES, bad = 0, checked = 0;

	if (mb == 0) {
		return 0;
	}
	if (pieces > MOST_PIECES) {
		pieces = MOST_PIECES;
	}
	sleep(wait_s);
	printf("mem_test: %u MB in %u pieces of %u MB, held %u s, then every page checked\n", pieces * PIECE_MB, pieces, PIECE_MB, hold_s);
	say_swap("before");
	for (unsigned p = 0; p < pieces; p++) {
		uint64_t *m = mmap(NULL, (size_t)PIECE_MB << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

		if (m == MAP_FAILED) {
			printf("mem_test: piece %u not mapped: stopping at %u MB\n", p, mapped * PIECE_MB);
			break;
		}
		for (uint64_t pg = 0; pg < pages_per_piece; pg++) {
			uint64_t n = (uint64_t)p * pages_per_piece + pg;

			for (uint64_t w = 0; w < WORDS; w++) {
				m[pg * WORDS + w] = word(n, w);
			}
		}
		piece[mapped++] = m;
		if ((mapped * PIECE_MB) % 512 == 0) {
			char when[48];

			snprintf(when, sizeof(when), "%u MB filled", mapped * PIECE_MB);
			say_swap(when);
		}
	}
	say_swap("all filled");
	for (unsigned s = 0; s < hold_s; s += 15) {
		sleep(15);
		say_swap("holding");
	}
	for (unsigned p = 0; p < mapped; p++) {
		for (uint64_t pg = 0; pg < pages_per_piece; pg++) {
			uint64_t n = (uint64_t)p * pages_per_piece + pg;
			const uint64_t *page = piece[p] + pg * WORDS;
			bool same = true;

			for (uint64_t w = 0; w < WORDS; w++) {
				if (page[w] != word(n, w)) {
					same = false;
					break;
				}
			}
			checked++;
			if (!same && bad++ < 5) {
				printf("mem_test: PAGE %llu CAME BACK DIFFERENT (piece %u)\n", (unsigned long long)n, p);
			}
		}
	}
	printf("mem_test: %llu pages checked, %llu different: %s\n", (unsigned long long)checked, (unsigned long long)bad,
	    bad == 0 ? "ALL INTACT" : "THE MEMORY CAME BACK WRONG");
	say_swap("checked");
	{
		DIR *d = opendir("/private/var/vm");
		struct dirent *e;

		while (d != NULL && (e = readdir(d)) != NULL) {
			char path[300];
			struct stat st;

			if (e->d_name[0] == '.') {
				continue;
			}
			snprintf(path, sizeof(path), "/private/var/vm/%s", e->d_name);
			if (stat(path, &st) == 0) {
				printf("mem_test: %s: %lld MB\n", path, (long long)(st.st_size >> 20));
			}
		}
		if (d == NULL) {
			printf("mem_test: /private/var/vm: not there\n");
		} else {
			closedir(d);
		}
	}
	for (unsigned p = 0; p < mapped; p++) {
		munmap(piece[p], (size_t)PIECE_MB << 20);
	}
	sleep(10);
	say_swap("let go");
	return bad == 0 ? 0 : 1;
}
