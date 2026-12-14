/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __EROFS_COMPAT_H
#define __EROFS_COMPAT_H

#include <linux/bug.h>
#include <linux/err.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/xattr.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/blk_types.h>
#include <linux/bio.h>
#include <linux/list.h>
#include <linux/string.h>

#ifndef PTR_ERR_OR_ZERO
static inline int __must_check PTR_ERR_OR_ZERO(__force const void *ptr)
{
	return IS_ERR(ptr) ? PTR_ERR(ptr) : 0;
}
#endif

#ifndef atomic_cond_read_relaxed
#define atomic_cond_read_relaxed(v, c) ({		\
	typeof(v) __ptr = (v);				\
	int VAL;					\
	for (;;) {					\
		VAL = atomic_read(__ptr);		\
		if (c)					\
			break;				\
		cpu_relax();				\
	}						\
	VAL;						\
})
#endif

static inline int erofs_bit_wait_killable(void *word)
{
	if (unlikely(fatal_signal_pending(current)))
		return -EINTR;
	schedule();
	return 0;
}

static inline int erofs_wait_on_bit_lock(void *word, int bit, unsigned mode)
{
	return wait_on_bit_lock(word, bit, erofs_bit_wait_killable, mode);
}

#ifndef clear_and_wake_up_bit
static inline void clear_and_wake_up_bit(int bit, void *word)
{
	clear_bit_unlock(bit, word);
	smp_mb__after_atomic();
	wake_up_bit(word, bit);
}
#endif

#ifndef page_ref_count
#define page_ref_count(page)	atomic_read(&(page)->_count)
#endif

#ifndef d_inode
#define d_inode(dentry)		((dentry)->d_inode)
#endif

#ifndef d_really_is_negative
#define d_really_is_negative(dentry)	(!(dentry)->d_inode)
#endif

#ifndef inode_nohighmem
static inline void inode_nohighmem(struct inode *inode)
{
}
#endif

#ifndef mapping_gfp_constraint
static inline gfp_t mapping_gfp_constraint(struct address_space *mapping,
					   gfp_t gfp_mask)
{
	return mapping_gfp_mask(mapping) & gfp_mask;
}
#endif

#ifndef readahead_gfp_mask
#define readahead_gfp_mask(mapping)	(mapping_gfp_mask(mapping) | __GFP_COLD)
#endif

#ifndef list_last_entry
#define list_last_entry(ptr, type, member) \
	list_entry((ptr)->prev, type, member)
#endif

#ifndef SB_RDONLY
#define SB_RDONLY	MS_RDONLY
#endif
#ifndef SB_NOATIME
#define SB_NOATIME	MS_NOATIME
#endif
#ifndef SB_POSIXACL
#define SB_POSIXACL	MS_POSIXACL
#endif
#ifndef sb_rdonly
#define sb_rdonly(sb)	((sb)->s_flags & MS_RDONLY)
#endif

static inline ssize_t erofs_strscpy(char *dest, const char *src, size_t count)
{
	size_t len;

	if (!count)
		return -E2BIG;

	len = strnlen(src, count);
	if (len >= count) {
		memcpy(dest, src, count - 1);
		dest[count - 1] = '\0';
		return -E2BIG;
	}
	memcpy(dest, src, len + 1);
	return (ssize_t)len;
}
#define strscpy erofs_strscpy

#ifndef xattr_prefix
#define xattr_prefix(h)	((h)->prefix)
#endif

typedef int blk_status_t;
#define bio_set_dev(bio, bdev)		((bio)->bi_bdev = (bdev))
#define erofs_submit_bio(bio)		submit_bio((bio)->bi_rw, (bio))

#ifndef __GFP_DIRECT_RECLAIM
#define __GFP_DIRECT_RECLAIM	__GFP_WAIT
#endif

#ifndef cmpxchg_relaxed
#define cmpxchg_relaxed		cmpxchg
#endif

#ifndef struct_size
#define struct_size(p, member, count) \
	(sizeof(*(p)) + (sizeof(*(p)->member) * (count)))
#endif

static inline void *erofs_kvmalloc(size_t size, gfp_t flags)
{
	void *ret;

	ret = kmalloc(size, flags | __GFP_NOWARN);
	if (!ret) {
		if (flags & __GFP_ZERO)
			ret = vzalloc(size);
		else
			ret = vmalloc(size);
	}
	return ret;
}

#ifndef kvmalloc_array
static inline void *kvmalloc_array(size_t n, size_t size, gfp_t flags)
{
	if (size != 0 && n > SIZE_MAX / size)
		return NULL;
	return erofs_kvmalloc(n * size, flags);
}
#endif

#ifndef kvzalloc
static inline void *kvzalloc(size_t size, gfp_t flags)
{
	return erofs_kvmalloc(size, flags | __GFP_ZERO);
}
#endif

#ifndef io_wait_event
#define ___io_wait_event(wq, condition) do {				\
	DEFINE_WAIT(__wait);						\
	for (;;) {							\
		prepare_to_wait(&(wq), &__wait, TASK_UNINTERRUPTIBLE);	\
		if (condition)						\
			break;						\
		io_schedule();						\
	}								\
	finish_wait(&(wq), &__wait);					\
} while (0)
#define io_wait_event(wq, condition) do {				\
	if (!(condition))						\
		___io_wait_event(wq, condition);			\
} while (0)
#endif

#endif /* __EROFS_COMPAT_H */
