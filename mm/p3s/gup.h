/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __MM_P3S_GUP_H
#define __MM_P3S_GUP_H

#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/p3s/gup.h>
#include <linux/p3s/iov_iter.h>
#include <linux/p3s/vma.h>
#include <linux/sched/mm.h>
#include <linux/uaccess.h>

static long __get_user_pages_locked(struct mm_struct *mm, unsigned long start,
				    unsigned long nr_pages, struct page **pages,
				    int *locked, unsigned int flags);

#ifdef CONFIG_ARM64_PER_PROCESS_PAGE_SIZE

static int check_vma_flags(struct vm_area_struct *vma, unsigned long gup_flags);
static struct vm_area_struct *gup_vma_lookup(struct mm_struct *mm,
					     unsigned long addr);
static bool gup_signal_pending(unsigned int flags);

static inline int p3s_window_vmas_ok(struct mm_struct *mm, unsigned long win,
				     unsigned int gup_flags,
				     struct vm_area_struct **vmap)
{
	unsigned int slice;

	for (slice = 0; slice < P3S_SLICES_PER_PAGE; slice++) {
		unsigned long addr = win + ((unsigned long)slice << PAGE_SHIFT_4KB);
		int err;

		if (!*vmap || addr < (*vmap)->vm_start || addr >= (*vmap)->vm_end) {
			*vmap = gup_vma_lookup(mm, addr);
			if (!*vmap)
				return -EFAULT;

			err = check_vma_flags(*vmap, gup_flags);
			if (err)
				return err;
		}
		if (vma_slice_offset(*vmap, addr) != slice)
			return -EFAULT;
	}

	return 0;
}

static inline bool p3s_slices_match(struct page **slices)
{
	unsigned int i;

	for (i = 1; i < P3S_SLICES_PER_PAGE; i++)
		if (slices[i] != slices[0])
			return false;

	return true;
}

static inline long p3s_gup_one_window(struct mm_struct *mm, unsigned long win,
				      struct page **out, int *locked,
				      bool *must_unlock,
				      struct vm_area_struct **vmap,
				      unsigned int gup_flags)
{
	bool pin = gup_flags & FOLL_PIN;
	unsigned int retries = 0;

	for (;;) {
		bool need_prefault =
			(gup_flags & (FOLL_WRITE | FOLL_NOFAULT)) == FOLL_WRITE;
		/*
		 * Defer FOLL_TOUCH to the fetch pass so prefaulting does not
		 * queue the folio onto lru_activate before sibling slices pack
		 * on !CONFIG_LRU_GEN.
		 */
		unsigned int fault_flags =
			gup_flags & ~(FOLL_GET | FOLL_PIN | FOLL_LONGTERM |
				      FOLL_TOUCH);
		int local_locked = 1;
		int *call_locked = (gup_flags & FOLL_UNLOCKABLE) ?
				   locked : &local_locked;
		struct page *slices[P3S_SLICES_PER_PAGE];
		long ret;

		ret = p3s_window_vmas_ok(mm, win, gup_flags, vmap);
		if (ret)
			return ret;

		if (need_prefault) {
			ret = __get_user_pages_locked(mm, win,
						      P3S_SLICES_PER_PAGE, NULL,
						      call_locked, fault_flags);
			if (*locked && ret == P3S_SLICES_PER_PAGE)
				need_prefault = false;
		}

		if (!need_prefault) {
			unsigned int fetch_flags =
				out ? gup_flags : (gup_flags | FOLL_GET);

			ret = __get_user_pages_locked(mm, win,
						      P3S_SLICES_PER_PAGE,
						      slices, call_locked,
						      fetch_flags);
			if (*locked && ret == P3S_SLICES_PER_PAGE) {
				if (p3s_slices_match(slices)) {
					if (out) {
						p3s_release_user_pages(slices + 1,
							P3S_SLICES_PER_PAGE - 1,
							pin);
						*out = slices[0];
					} else {
						p3s_release_user_pages(slices,
							P3S_SLICES_PER_PAGE,
							false);
					}

					return 1;
				}
				p3s_release_user_pages(slices,
						       P3S_SLICES_PER_PAGE, pin);

				return -EFAULT;
			}
			if (ret > 0)
				p3s_release_user_pages(slices, ret, pin);
		}

		if (*locked) {
			int probe_locked = 1;
			long probe_ret;

			if (ret < 0)
				return ret;
			if (ret > 0 && ret < P3S_SLICES_PER_PAGE) {
				unsigned long addr = win +
					((unsigned long)ret << PAGE_SHIFT_4KB);

				probe_ret = __get_user_pages_locked(mm, addr, 1,
					NULL, &probe_locked,
					fault_flags & ~FOLL_UNLOCKABLE);
				if (probe_ret < 0)
					return probe_ret;
				if (probe_ret == 0 && (gup_flags & FOLL_NOWAIT))
					return 0;
				if (probe_ret == 1 &&
				    ++retries <= 2 * P3S_SLICES_PER_PAGE) {
					*vmap = NULL;
					continue;
				}

				return -EFAULT;
			}

			return (gup_flags & FOLL_NOWAIT) ? 0 : -EFAULT;
		}

		*must_unlock = true;
		*vmap = NULL;
		if (ret <= 0)
			return ret;
		if (gup_signal_pending(gup_flags))
			return -EINTR;
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		*locked = 1;
		if (++retries >= 2 * P3S_SLICES_PER_PAGE)
			gup_flags &= ~FOLL_UNLOCKABLE;
	}
}

/*
 * Classic public GUP on a 4KB mm: @nr_pages counts 16KB windows and each
 * window must map slices 0..3 of a single 16KB page. Untouched writable
 * windows are faulted in first so sibling lookaround packs all four slices.
 */
static inline long p3s_gup_native_locked(struct mm_struct *mm,
					 unsigned long start,
					 unsigned long nr_pages,
					 struct page **pages, int *locked,
					 unsigned int gup_flags)
{
	struct vm_area_struct *vma = NULL;
	bool must_unlock = false;
	unsigned long done = 0;
	unsigned long win;
	long ret = 0;

	P3S_CONTEXT_REMOTE_MM(mm);

	if (!nr_pages)
		return 0;

	if (!*locked) {
		if (mmap_read_lock_killable(mm))
			return -EAGAIN;
		must_unlock = true;
		*locked = 1;
	} else {
		mmap_assert_locked(mm);
	}

	win = untagged_addr_remote(mm, start) & PAGE_MASK_KERNEL;
	while (done < nr_pages) {
		if (win > TASK_SIZE_MAX - PAGE_SIZE_KERNEL) {
			ret = -EFAULT;
			break;
		}
		ret = p3s_gup_one_window(mm, win, pages ? &pages[done] : NULL,
					 locked, &must_unlock, &vma, gup_flags);
		if (ret != 1)
			break;

		done++;
		win += PAGE_SIZE_KERNEL;
	}

	if (must_unlock && *locked) {
		mmap_read_unlock(mm);
		*locked = 0;
	}

	if (!done) {
		if (WARN_ON_ONCE(ret == 0 && !(gup_flags & FOLL_NOWAIT)))
			return -EFAULT;

		return ret;
	}

	return done;
}

static inline long p3s_gup_locked(struct mm_struct *mm, unsigned long start,
				  unsigned long nr_pages, struct page **pages,
				  int *locked, unsigned int gup_flags)
{
	if (mm_is_p3s_4k(mm))
		return p3s_gup_native_locked(mm, start, nr_pages, pages, locked,
					     gup_flags);

	return __get_user_pages_locked(mm, start, nr_pages, pages, locked,
				       gup_flags);
}

#else /* !CONFIG_ARM64_PER_PROCESS_PAGE_SIZE */

static inline long p3s_gup_locked(struct mm_struct *mm, unsigned long start,
				  unsigned long nr_pages, struct page **pages,
				  int *locked, unsigned int gup_flags)
{
	return __get_user_pages_locked(mm, start, nr_pages, pages, locked,
				       gup_flags);
}

#endif /* CONFIG_ARM64_PER_PROCESS_PAGE_SIZE */

#endif /* __MM_P3S_GUP_H */
