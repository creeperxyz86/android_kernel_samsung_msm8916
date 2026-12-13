/*
 * ARMv8.1 LSE atomic and EL0 CPU ID MRS emulation for ARMv8.0-A (Cortex-A53)
 *
 * Allows AArch64 Android 15 userspace binaries built with ARMv8.1+ LSE atomics
 * (CAS/CASP/SWP/LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN) or EL0
 * CPU-ID MRS instructions to execute atomically on ARMv8.0 cores via
 * exclusive load/store pairs (LDAXR/STLXR, LDAXP/STLXP) and undef hooks.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/atomic.h>

#include <asm/cputype.h>
#include <asm/ptrace.h>
#include <asm/system_misc.h>
#include <asm/traps.h>

static u64 lse_cas_count;
static u64 lse_casp_count;
static u64 lse_swp_count;
static u64 lse_ldop_count;
static u64 lse_mrs_count;

static atomic_t lse_first_logged = ATOMIC_INIT(0);
static atomic_t mrs_first_logged = ATOMIC_INIT(0);

static inline u64 lse_read_reg(const struct pt_regs *regs, u32 reg)
{
	return (reg == 31) ? 0ULL : regs->regs[reg];
}

static inline void lse_write_reg(struct pt_regs *regs, u32 reg, u64 val)
{
	if (reg != 31)
		regs->regs[reg] = val;
}

static void lse_send_sig(struct pt_regs *regs, unsigned long uaddr,
			 int sig, int code, const char *reason)
{
	siginfo_t info;

	if (is_global_init(current) ||
	    (show_unhandled_signals && printk_ratelimit())) {
		pr_err("%s[%d]: %s at pc=%016llx addr=%016lx\n",
		       current->comm, task_pid_nr(current), reason,
		       regs->pc, uaddr);
		if (is_global_init(current))
			__show_regs(regs);
	}

	memset(&info, 0, sizeof(info));
	info.si_signo = sig;
	info.si_errno = 0;
	info.si_code = code;
	info.si_addr = (void __user *)uaddr;
	current->thread.fault_address = uaddr;
	current->thread.fault_code = 0;
	force_sig_info(sig, &info, current);
}

#define DEFINE_LSE_CAS(name, sfx, rw, cmp_op, mask)			\
static int emulate_cas_##name(unsigned long uaddr, u64 cmpval,		\
			      u64 newval, u64 *old_out)			\
{									\
	u64 _old = 0;							\
	int res, err;							\
	cmpval &= (mask);						\
	__asm__ __volatile__(						\
	"1:	ldaxr" #sfx "	%" rw "1, [%3]\n"			\
	"	cmp	%" cmp_op "1, %" cmp_op "4\n"			\
	"	b.ne	3f\n"						\
	"2:	stlxr" #sfx "	%w0, %" rw "5, [%3]\n"			\
	"	cbnz	%w0, 1b\n"					\
	"	mov	%w2, #0\n"					\
	"	b	4f\n"						\
	"3:	clrex\n"						\
	"	mov	%w2, #0\n"					\
	"4:\n"								\
	"	.section	.fixup,\"ax\"\n"			\
	"	.align		2\n"					\
	"5:	mov	%w2, %6\n"					\
	"	b	4b\n"						\
	"	.previous\n"						\
	"	.section	__ex_table,\"a\"\n"			\
	"	.align		3\n"					\
	"	.quad		1b, 5b\n"				\
	"	.quad		2b, 5b\n"				\
	"	.previous"						\
	: "=&r" (res), "=&r" (_old), "=&r" (err)			\
	: "r" (uaddr), "r" (cmpval), "r" (newval), "i" (-EFAULT)	\
	: "cc", "memory");						\
	if (!err)							\
		*old_out = _old;					\
	return err;							\
}

DEFINE_LSE_CAS(8,  b, "w", "w", 0xffULL)
DEFINE_LSE_CAS(16, h, "w", "w", 0xffffULL)
DEFINE_LSE_CAS(32,  , "w", "w", 0xffffffffULL)
DEFINE_LSE_CAS(64,  , "",  "",  ~0ULL)

#define DEFINE_LSE_CASP(name, rw, mask)					\
static int emulate_casp_##name(unsigned long uaddr,			\
			       u64 cmp0, u64 cmp1,			\
			       u64 new0, u64 new1,			\
			       u64 *old0_out, u64 *old1_out)		\
{									\
	u64 _old0 = 0, _old1 = 0;					\
	int res, err;							\
	cmp0 &= (mask);							\
	cmp1 &= (mask);							\
	__asm__ __volatile__(						\
	"1:	ldaxp	%" rw "1, %" rw "2, [%4]\n"			\
	"	cmp	%" rw "1, %" rw "5\n"				\
	"	b.ne	3f\n"						\
	"	cmp	%" rw "2, %" rw "6\n"				\
	"	b.ne	3f\n"						\
	"2:	stlxp	%w0, %" rw "7, %" rw "8, [%4]\n"		\
	"	cbnz	%w0, 1b\n"					\
	"	mov	%w3, #0\n"					\
	"	b	4f\n"						\
	"3:	clrex\n"						\
	"	mov	%w3, #0\n"					\
	"4:\n"								\
	"	.section	.fixup,\"ax\"\n"			\
	"	.align		2\n"					\
	"5:	mov	%w3, %9\n"					\
	"	b	4b\n"						\
	"	.previous\n"						\
	"	.section	__ex_table,\"a\"\n"			\
	"	.align		3\n"					\
	"	.quad		1b, 5b\n"				\
	"	.quad		2b, 5b\n"				\
	"	.previous"						\
	: "=&r" (res), "=&r" (_old0), "=&r" (_old1), "=&r" (err)	\
	: "r" (uaddr), "r" (cmp0), "r" (cmp1),				\
	  "r" (new0), "r" (new1), "i" (-EFAULT)				\
	: "cc", "memory");						\
	if (!err) {							\
		*old0_out = _old0;					\
		*old1_out = _old1;					\
	}								\
	return err;							\
}

DEFINE_LSE_CASP(32, "w", 0xffffffffULL)
DEFINE_LSE_CASP(64, "",  ~0ULL)

#define DEFINE_LSE_RMW(name, sfx, rw, body_asm, arg_prep)		\
static int emulate_rmw_##name(unsigned long uaddr, u64 arg,		\
			      u64 *old_out)				\
{									\
	u64 _old = 0, _new = 0;						\
	int res, err;							\
	arg_prep;							\
	__asm__ __volatile__(						\
	"1:	ldaxr" #sfx "	%" rw "1, [%4]\n"			\
	body_asm							\
	"2:	stlxr" #sfx "	%w0, %" rw "3, [%4]\n"			\
	"	cbnz	%w0, 1b\n"					\
	"	mov	%w2, #0\n"					\
	"3:\n"								\
	"	.section	.fixup,\"ax\"\n"			\
	"	.align		2\n"					\
	"4:	mov	%w2, %6\n"					\
	"	b	3b\n"						\
	"	.previous\n"						\
	"	.section	__ex_table,\"a\"\n"			\
	"	.align		3\n"					\
	"	.quad		1b, 4b\n"				\
	"	.quad		2b, 4b\n"				\
	"	.previous"						\
	: "=&r" (res), "=&r" (_old), "=&r" (err), "=&r" (_new)		\
	: "r" (uaddr), "r" (arg), "i" (-EFAULT)				\
	: "cc", "memory");						\
	if (!err)							\
		*old_out = _old;					\
	return err;							\
}

#define DEFINE_RMW_ALL_SIZES(op, body_w, body_x)			\
	DEFINE_LSE_RMW(op##_8,  b, "w", body_w, (void)0)		\
	DEFINE_LSE_RMW(op##_16, h, "w", body_w, (void)0)		\
	DEFINE_LSE_RMW(op##_32,  , "w", body_w, (void)0)		\
	DEFINE_LSE_RMW(op##_64,  , "",  body_x, (void)0)

DEFINE_RMW_ALL_SIZES(swp, "	mov	%w3, %w5\n", "	mov	%3, %5\n")
DEFINE_RMW_ALL_SIZES(add, "	add	%w3, %w1, %w5\n", "	add	%3, %1, %5\n")
DEFINE_RMW_ALL_SIZES(clr, "	bic	%w3, %w1, %w5\n", "	bic	%3, %1, %5\n")
DEFINE_RMW_ALL_SIZES(eor, "	eor	%w3, %w1, %w5\n", "	eor	%3, %1, %5\n")
DEFINE_RMW_ALL_SIZES(set, "	orr	%w3, %w1, %w5\n", "	orr	%3, %1, %5\n")

DEFINE_LSE_RMW(umax_8,  b, "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, hi\n", arg &= 0xffULL)
DEFINE_LSE_RMW(umax_16, h, "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, hi\n", arg &= 0xffffULL)
DEFINE_LSE_RMW(umax_32,  , "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, hi\n", (void)0)
DEFINE_LSE_RMW(umax_64,  , "",  "	cmp	%1, %5\n	csel	%3, %1, %5, hi\n", (void)0)

DEFINE_LSE_RMW(umin_8,  b, "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, lo\n", arg &= 0xffULL)
DEFINE_LSE_RMW(umin_16, h, "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, lo\n", arg &= 0xffffULL)
DEFINE_LSE_RMW(umin_32,  , "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, lo\n", (void)0)
DEFINE_LSE_RMW(umin_64,  , "",  "	cmp	%1, %5\n	csel	%3, %1, %5, lo\n", (void)0)

DEFINE_LSE_RMW(smax_8,  b, "w", "	sxtb	%w3, %w1\n	cmp	%w3, %w5\n	csel	%w3, %w3, %w5, gt\n", arg = (u64)(s64)(s8)arg)
DEFINE_LSE_RMW(smax_16, h, "w", "	sxth	%w3, %w1\n	cmp	%w3, %w5\n	csel	%w3, %w3, %w5, gt\n", arg = (u64)(s64)(s16)arg)
DEFINE_LSE_RMW(smax_32,  , "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, gt\n", (void)0)
DEFINE_LSE_RMW(smax_64,  , "",  "	cmp	%1, %5\n	csel	%3, %1, %5, gt\n", (void)0)

DEFINE_LSE_RMW(smin_8,  b, "w", "	sxtb	%w3, %w1\n	cmp	%w3, %w5\n	csel	%w3, %w3, %w5, lt\n", arg = (u64)(s64)(s8)arg)
DEFINE_LSE_RMW(smin_16, h, "w", "	sxth	%w3, %w1\n	cmp	%w3, %w5\n	csel	%w3, %w3, %w5, lt\n", arg = (u64)(s64)(s16)arg)
DEFINE_LSE_RMW(smin_32,  , "w", "	cmp	%w1, %w5\n	csel	%w3, %w1, %w5, lt\n", (void)0)
DEFINE_LSE_RMW(smin_64,  , "",  "	cmp	%1, %5\n	csel	%3, %1, %5, lt\n", (void)0)

typedef int (*lse_rmw_fn_t)(unsigned long uaddr, u64 arg, u64 *old_out);

static const lse_rmw_fn_t rmw_table[9][4] = {
	[0] = { emulate_rmw_add_8,  emulate_rmw_add_16,  emulate_rmw_add_32,  emulate_rmw_add_64  },
	[1] = { emulate_rmw_clr_8,  emulate_rmw_clr_16,  emulate_rmw_clr_32,  emulate_rmw_clr_64  },
	[2] = { emulate_rmw_eor_8,  emulate_rmw_eor_16,  emulate_rmw_eor_32,  emulate_rmw_eor_64  },
	[3] = { emulate_rmw_set_8,  emulate_rmw_set_16,  emulate_rmw_set_32,  emulate_rmw_set_64  },
	[4] = { emulate_rmw_smax_8, emulate_rmw_smax_16, emulate_rmw_smax_32, emulate_rmw_smax_64 },
	[5] = { emulate_rmw_smin_8, emulate_rmw_smin_16, emulate_rmw_smin_32, emulate_rmw_smin_64 },
	[6] = { emulate_rmw_umax_8, emulate_rmw_umax_16, emulate_rmw_umax_32, emulate_rmw_umax_64 },
	[7] = { emulate_rmw_umin_8, emulate_rmw_umin_16, emulate_rmw_umin_32, emulate_rmw_umin_64 },
	[8] = { emulate_rmw_swp_8,  emulate_rmw_swp_16,  emulate_rmw_swp_32,  emulate_rmw_swp_64  },
};

static inline void log_first_lse(struct pt_regs *regs, unsigned int instr)
{
	if (atomic_read(&lse_first_logged) == 0 &&
	    atomic_cmpxchg(&lse_first_logged, 0, 1) == 0) {
		pr_err("lse_emulate: first ARMv8.1 LSE atomic 0x%08x at pc=%016llx (%s[%d])\n",
		       instr, regs->pc, current->comm, task_pid_nr(current));
	}
}

static int lse_validate_uaddr(struct pt_regs *regs, unsigned long uaddr,
			      unsigned long bytes)
{
	if (uaddr & (bytes - 1)) {
		lse_send_sig(regs, uaddr, SIGBUS, BUS_ADRALN,
			     "unaligned LSE atomic access");
		return -EINVAL;
	}
	if (!access_ok(VERIFY_WRITE, (void __user *)uaddr, bytes)) {
		lse_send_sig(regs, uaddr, SIGSEGV, SEGV_MAPERR,
			     "invalid user address in LSE atomic");
		return -EFAULT;
	}
	return 0;
}

/*
 * CAS{A}{L}{B,H}: bits [29:23]=0010001, [21]=1, [14:10]=11111
 */
static int lse_cas_handler(struct pt_regs *regs, unsigned int instr)
{
	u32 size = (instr >> 30) & 3;
	u32 rs = (instr >> 16) & 0x1f;
	u32 rn = (instr >> 5) & 0x1f;
	u32 rt = instr & 0x1f;
	unsigned long bytes = 1UL << size;
	unsigned long uaddr = (rn == 31) ? regs->sp : regs->regs[rn];
	u64 cmpval = lse_read_reg(regs, rs);
	u64 newval = lse_read_reg(regs, rt);
	u64 oldval = 0;
	int err;

	log_first_lse(regs, instr);

	if (lse_validate_uaddr(regs, uaddr, bytes))
		return 0;

	switch (size) {
	case 0:
		err = emulate_cas_8(uaddr, cmpval, newval, &oldval);
		break;
	case 1:
		err = emulate_cas_16(uaddr, cmpval, newval, &oldval);
		break;
	case 2:
		err = emulate_cas_32(uaddr, cmpval, newval, &oldval);
		break;
	default:
		err = emulate_cas_64(uaddr, cmpval, newval, &oldval);
		break;
	}

	if (err) {
		lse_send_sig(regs, uaddr, SIGSEGV, SEGV_ACCERR,
			     "LSE CAS page fault");
		return 0;
	}

	lse_write_reg(regs, rs, oldval);
	regs->pc += 4;
	lse_cas_count++;
	return 0;
}

/*
 * CASP{A}{L}: bits [31]=0, [29:23]=0010000, [21]=1, [14:10]=11111
 */
static int lse_casp_handler(struct pt_regs *regs, unsigned int instr)
{
	u32 sz = (instr >> 30) & 1;
	u32 rs = (instr >> 16) & 0x1f;
	u32 rn = (instr >> 5) & 0x1f;
	u32 rt = instr & 0x1f;
	unsigned long bytes = sz ? 16UL : 8UL;
	unsigned long uaddr = (rn == 31) ? regs->sp : regs->regs[rn];
	u64 cmp0, cmp1, new0, new1, old0 = 0, old1 = 0;
	int err;

	if ((rs & 1) || (rt & 1) || rs >= 30 || rt >= 30)
		return 1;

	log_first_lse(regs, instr);

	if (lse_validate_uaddr(regs, uaddr, bytes))
		return 0;

	cmp0 = lse_read_reg(regs, rs);
	cmp1 = lse_read_reg(regs, rs + 1);
	new0 = lse_read_reg(regs, rt);
	new1 = lse_read_reg(regs, rt + 1);

	if (sz)
		err = emulate_casp_64(uaddr, cmp0, cmp1, new0, new1,
				      &old0, &old1);
	else
		err = emulate_casp_32(uaddr, cmp0, cmp1, new0, new1,
				      &old0, &old1);

	if (err) {
		lse_send_sig(regs, uaddr, SIGSEGV, SEGV_ACCERR,
			     "LSE CASP page fault");
		return 0;
	}

	lse_write_reg(regs, rs, old0);
	lse_write_reg(regs, rs + 1, old1);
	regs->pc += 4;
	lse_casp_count++;
	return 0;
}

/*
 * SWP{A}{L}{B,H} and LD{ADD,CLR,EOR,SET,SMAX,SMIN,UMAX,UMIN}{A}{L}{B,H}
 * (includes ST* aliases where Rt == 31).
 */
static int lse_rmw_handler(struct pt_regs *regs, unsigned int instr)
{
	u32 size = (instr >> 30) & 3;
	u32 rs = (instr >> 16) & 0x1f;
	u32 o3 = (instr >> 15) & 1;
	u32 opc = (instr >> 12) & 7;
	u32 rn = (instr >> 5) & 0x1f;
	u32 rt = instr & 0x1f;
	unsigned long bytes = 1UL << size;
	unsigned long uaddr = (rn == 31) ? regs->sp : regs->regs[rn];
	u64 arg = lse_read_reg(regs, rs);
	u64 oldval = 0;
	int row;
	int err;

	if (o3) {
		if (opc != 0)
			return 1;
		row = 8;
	} else {
		row = opc;
	}

	log_first_lse(regs, instr);

	if (lse_validate_uaddr(regs, uaddr, bytes))
		return 0;

	err = rmw_table[row][size](uaddr, arg, &oldval);
	if (err) {
		lse_send_sig(regs, uaddr, SIGSEGV, SEGV_ACCERR,
			     "LSE atomic page fault");
		return 0;
	}

	lse_write_reg(regs, rt, oldval);
	regs->pc += 4;
	if (o3)
		lse_swp_count++;
	else
		lse_ldop_count++;
	return 0;
}

/*
 * Emulate EL0 MRS reads of ARM64 CPU identification registers so userspace
 * CPU feature discovery works cleanly on 3.10 without Linux 4.11 MRS traps.
 */
static int mrs_id_handler(struct pt_regs *regs, unsigned int instr)
{
	u32 sysreg = instr & 0x000fffe0;
	u32 rt = instr & 0x1f;
	u64 val = 0;

	switch (sysreg) {
	case 0x00080000: /* MIDR_EL1 */
		val = read_cpuid_id();
		break;
	case 0x000800c0: /* REVIDR_EL1 */
	case 0x00080420: /* ID_AA64PFR1_EL1 */
	case 0x00080480: /* ID_AA64ZFR0_EL1 */
	case 0x00080500: /* ID_AA64DFR0_EL1 */
	case 0x00080520: /* ID_AA64DFR1_EL1 */
	case 0x00080580: /* ID_AA64AFR0_EL1 */
	case 0x000805a0: /* ID_AA64AFR1_EL1 */
	case 0x00080620: /* ID_AA64ISAR1_EL1 */
	case 0x00080720: /* ID_AA64MMFR1_EL1 */
		val = 0;
		break;
	case 0x00080400: /* ID_AA64PFR0_EL1 (EL0/EL1/FP/ASIMD/GIC only) */
		val = read_cpuid(ID_AA64PFR0_EL1) & 0x0fffffffULL;
		break;
	case 0x00080600: /* ID_AA64ISAR0_EL1 (AES/PMULL/SHA1/SHA2/CRC32; no LSE) */
		val = read_cpuid(ID_AA64ISAR0_EL1) & 0x000ffff0ULL;
		break;
	case 0x00080700: /* ID_AA64MMFR0_EL1 (PARange only) */
		val = read_cpuid(ID_AA64MMFR0_EL1) & 0xfULL;
		break;
	case 0x000b0020: /* CTR_EL0 */
		val = read_cpuid_cachetype();
		break;
	case 0x000b00e0: /* DCZID_EL0 */
		val = read_cpuid(DCZID_EL0);
		break;
	default:
		return 1;
	}

	if (atomic_read(&mrs_first_logged) == 0 &&
	    atomic_cmpxchg(&mrs_first_logged, 0, 1) == 0) {
		pr_err("lse_emulate: first EL0 MRS sysreg=0x%05x at pc=%016llx (%s[%d])\n",
		       sysreg >> 5, regs->pc, current->comm,
		       task_pid_nr(current));
	}

	lse_write_reg(regs, rt, val);
	regs->pc += 4;
	lse_mrs_count++;
	return 0;
}

static struct undef_hook lse_cas_hook = {
	.instr_mask	= 0x3fa07c00,
	.instr_val	= 0x08a07c00,
	.pstate_mask	= PSR_MODE_MASK | PSR_MODE32_BIT,
	.pstate_val	= PSR_MODE_EL0t,
	.fn		= lse_cas_handler,
};

static struct undef_hook lse_casp_hook = {
	.instr_mask	= 0xbfa07c00,
	.instr_val	= 0x08207c00,
	.pstate_mask	= PSR_MODE_MASK | PSR_MODE32_BIT,
	.pstate_val	= PSR_MODE_EL0t,
	.fn		= lse_casp_handler,
};

static struct undef_hook lse_rmw_hook = {
	.instr_mask	= 0x3f200c00,
	.instr_val	= 0x38200000,
	.pstate_mask	= PSR_MODE_MASK | PSR_MODE32_BIT,
	.pstate_val	= PSR_MODE_EL0t,
	.fn		= lse_rmw_handler,
};

static struct undef_hook mrs_id_hook = {
	.instr_mask	= 0xfff00000,
	.instr_val	= 0xd5300000,
	.pstate_mask	= PSR_MODE_MASK | PSR_MODE32_BIT,
	.pstate_val	= PSR_MODE_EL0t,
	.fn		= mrs_id_handler,
};

static int __init lse_emulate_init(void)
{
	register_undef_hook(&lse_cas_hook);
	register_undef_hook(&lse_casp_hook);
	register_undef_hook(&lse_rmw_hook);
	register_undef_hook(&mrs_id_hook);
	pr_err("lse_emulate: registered ARMv8.1 LSE & EL0 MRS hooks\n");
	return 0;
}
arch_initcall(lse_emulate_init);

static int __init lse_emulate_debugfs_init(void)
{
	struct dentry *dir = debugfs_create_dir("lse_emulate", NULL);

	if (dir) {
		debugfs_create_u64("cas_count", S_IRUGO, dir, &lse_cas_count);
		debugfs_create_u64("casp_count", S_IRUGO, dir, &lse_casp_count);
		debugfs_create_u64("swp_count", S_IRUGO, dir, &lse_swp_count);
		debugfs_create_u64("ldop_count", S_IRUGO, dir, &lse_ldop_count);
		debugfs_create_u64("mrs_count", S_IRUGO, dir, &lse_mrs_count);
	}
	return 0;
}
late_initcall(lse_emulate_debugfs_init);
