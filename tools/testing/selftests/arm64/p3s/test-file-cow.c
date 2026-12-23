// SPDX-License-Identifier: GPL-2.0-only
/*
 * COW the 4K slices of a private file mapping (or /dev/zero) in an order where
 * the first one is not the lowest, then reclaim them. The slices can share one
 * folio, whose index is that of the slice that faulted first, and reclaim must
 * still find all of them through the rmap.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define P4K 4096UL
#define NR 1024UL
#define PM_SWAP (1ULL << 62)

static const unsigned int order[4] = { 2, 0, 3, 1 };

static void check(int ok, const char *what)
{
	if (!ok) {
		perror(what);
		exit(1);
	}
}

static unsigned char val(unsigned long page, unsigned int gen)
{
	return page * 7 + gen * 31 + 1;
}

static void verify(const unsigned char *p, unsigned int gen, const char *what)
{
	for (unsigned long i = 0; i < NR; i++)
		for (unsigned long j = 0; j < P4K; j += 512)
			if (p[i * P4K + j] != val(i, gen)) {
				printf("FAIL: %s: page %lu offset %lu: %u, expected %u\n",
				       what, i, j, p[i * P4K + j], val(i, gen));
				exit(1);
			}
}

static unsigned long swapped(const unsigned char *p)
{
	unsigned long n = 0;
	uint64_t e;
	int fd = open("/proc/self/pagemap", O_RDONLY);

	check(fd >= 0, "pagemap");
	for (unsigned long i = 0; i < NR; i++) {
		check(pread(fd, &e, 8, ((uintptr_t)p / P4K + i) * 8) == 8, "pread");
		n += !!(e & PM_SWAP);
	}
	close(fd);
	return n;
}

static void fill(unsigned char *p, unsigned int gen)
{
	/* The first pass reads some slices, so both COW paths are used */
	for (unsigned long i = 0; i < NR; i += 8)
		(void)*(volatile unsigned char *)(p + i * P4K);
	for (unsigned int k = 0; k < 4; k++)
		for (unsigned long i = order[k]; i < NR; i += 4)
			memset(p + i * P4K, val(i, gen), P4K);
}

static void run(int fd, unsigned long off, int need_swap, const char *what)
{
	unsigned long n;
	unsigned char *p;
	int status;
	pid_t pid;

	p = mmap(NULL, NR * P4K, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, off);
	check(p != MAP_FAILED, "mmap");
	fill(p, 1);
	verify(p, 1, what);
	for (unsigned int i = 0; i < 3; i++)
		check(!madvise(p, NR * P4K, MADV_PAGEOUT), "MADV_PAGEOUT");
	n = swapped(p);
	printf("%s: %lu of %lu pages swapped\n", what, n, NR);
	if (need_swap && n < NR * 9 / 10) {
		printf("FAIL: %s: reclaim missed slices\n", what);
		exit(1);
	}
	verify(p, 1, what);

	/* Split the VMA inside a 16K window, then reclaim and fork again */
	check(!mprotect(p + 5 * P4K, 9 * P4K, PROT_READ), "mprotect");
	check(!madvise(p, NR * P4K, MADV_PAGEOUT), "MADV_PAGEOUT split");
	verify(p, 1, "split");
	check(!mprotect(p + 5 * P4K, 9 * P4K, PROT_READ | PROT_WRITE), "mprotect back");
	pid = fork();
	check(pid >= 0, "fork");
	if (!pid) {
		fill(p, 2);
		madvise(p, NR * P4K, MADV_PAGEOUT);
		verify(p, 2, "child");
		_exit(0);
	}
	check(waitpid(pid, &status, 0) == pid, "waitpid");
	if (status) {
		printf("FAIL: %s: child status %#x\n", what, status);
		exit(1);
	}
	verify(p, 1, "parent after child COW");
	check(!munmap(p, NR * P4K), "munmap");
}

int main(int argc, char **argv)
{
	char name[] = "p3s-file-cow-XXXXXX", line[256];
	static unsigned char buf[P4K];
	int need_swap = 0, fd;
	FILE *f;

	setvbuf(stdout, NULL, _IONBF, 0);
	(void)argc;
	(void)argv;
	if (sysconf(_SC_PAGESIZE) != 4096) {
		puts("SKIP: not a 4K process");
		return 4;
	}
	f = fopen("/proc/swaps", "r");
	if (f) {
		while (fgets(line, sizeof(line), f))
			need_swap++;
		fclose(f);
	}
	need_swap = need_swap > 1;
	fd = mkstemp(name);
	check(fd >= 0, "mkstemp");
	unlink(name);
	memset(buf, 0xee, sizeof(buf));
	for (unsigned long i = 0; i < NR + 4; i++)
		check(write(fd, buf, P4K) == (ssize_t)P4K, "write");
	for (unsigned long s = 0; s < 4; s++) {
		snprintf(line, sizeof(line), "private file, slice %lu", s);
		run(fd, s * P4K, need_swap, line);
	}
	close(fd);
	fd = open("/dev/zero", O_RDWR);
	check(fd >= 0, "/dev/zero");
	run(fd, 0, need_swap, "private /dev/zero");
	run(fd, P4K, need_swap, "private /dev/zero, slice 1");
	puts("PASS: private file slices survive COW, reclaim, split and fork");
	return 0;
}
