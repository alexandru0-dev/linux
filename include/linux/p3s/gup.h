/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_P3S_GUP_H
#define _LINUX_P3S_GUP_H

#include <linux/errno.h>
#include <linux/pgtable.h>
#include <linux/p3s/mm.h>
#include <linux/sched.h>

struct page;

long get_user_pages_remote(struct mm_struct *mm, unsigned long start,
			   unsigned long nr_pages, unsigned int gup_flags,
			   struct page **pages, int *locked);
int get_user_pages_fast(unsigned long start, int nr_pages,
			unsigned int gup_flags, struct page **pages);

#ifdef CONFIG_ARM64_PER_PROCESS_PAGE_SIZE
long p3s_gup_4k_remote(struct mm_struct *mm, unsigned long start,
		       unsigned long nr_pages, unsigned int gup_flags,
		       bool pin, struct page **pages, int *locked);
int p3s_get_user_slice_page_4k(unsigned long addr, unsigned int gup_flags,
			       struct page **page);
#else
static inline long p3s_gup_4k_remote(struct mm_struct *mm, unsigned long start,
				     unsigned long nr_pages,
				     unsigned int gup_flags, bool pin,
				     struct page **pages, int *locked)
{
	return -EINVAL;
}

static inline int p3s_get_user_slice_page_4k(unsigned long addr,
					     unsigned int gup_flags,
					     struct page **page)
{
	return -EINVAL;
}
#endif

/**
 * p3s_get_user_slice_page_locked - Get one process page under mmap_lock
 * @mm: Target mm_struct whose mmap_lock is held
 * @addr: User virtual address of the target slice
 * @gup_flags: FOLL_* lookup flags
 * @page: Output pointer receiving the host struct page
 *
 * Return: 1 on success, 0 or negative errno on failure.
 */
static inline long p3s_get_user_slice_page_locked(struct mm_struct *mm,
						  unsigned long addr,
						  unsigned int gup_flags,
						  struct page **page)
{
	if (!mm_is_p3s_4k(mm))
		return get_user_pages_remote(mm, addr, 1, gup_flags, page,
					     NULL);

	return p3s_gup_4k_remote(mm, addr, 1, gup_flags, false, page, NULL);
}

/**
 * p3s_get_user_slice_page - Get one process page of current unlocked
 * @addr: User virtual address in current->mm
 * @gup_flags: FOLL_* lookup flags
 * @page: Output pointer receiving the host struct page
 *
 * Return: 1 on success, 0 or negative errno on failure.
 */
static inline int p3s_get_user_slice_page(unsigned long addr,
					  unsigned int gup_flags,
					  struct page **page)
{
	if (!mm_is_p3s_4k(current->mm))
		return get_user_pages_fast(addr, 1, gup_flags, page);

	return p3s_get_user_slice_page_4k(addr, gup_flags, page);
}

#endif /* _LINUX_P3S_GUP_H */
