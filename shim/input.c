/*
 * ugg input bring-up (shim only): touch power/clock/pinmux, then a short
 * poll of the Goodix GT9xx and the power / volume keys so the hardware can be
 * verified before XNU exists.
 *
 * Hardware from ugg's own device tree:
 *   goodix@5d on i2c@78b7000 (BLSP1 QUP3, qcom,i2c-msm-v2, 400 kHz)
 *       irq gpio 65, reset gpio 64, power_ldo gpio 47
 *       vdd_ana = RPM L10 2.85 V      (verified: mido's L10 vote works here too)
 *       vcc_i2c = RPM L6  1.8 V
 *   gpio_keys vol_up, PMI8937 PON KPDPWR / RESIN
 *
 * The power and pinmux sequence is the one the mido port verified on hardware;
 * only the touch register protocol differs (GT9xx uses 16-bit register
 * addresses, and its ID lives at 0x8140). input_setup() runs before every XNU
 * jump: the RPM vote and the pad state persist into the kernel.
 */
#include <stdint.h>
#include "console.h"
#include "mido_compat.h"
#include "spmi.h"
#include "rpm.h"
#include "input.h"

#define TLMM_CFG(n)  (TLMM_BASE + 0x1000u * (uint32_t)(n))
#define TLMM_IO(n)   (TLMM_BASE + 0x1000u * (uint32_t)(n) + 4u)
/*
 * GCC addresses, from mainline drivers/clk/qcom/gcc-msm8917.c (MSM8917/8937
 * share this block), base 0x01800000:
 *
 *   gcc_blsp1_ahb_clk            halt_reg 0x01008, voted through
 *                               APCS_CLOCK_BRANCH_ENA_VOTE (0x45004) BIT(10)
 *   gcc_blsp1_qup3_i2c_apps_clk halt_reg 0x04020, enable_reg 0x04020 BIT(0)
 *   blsp1_qup3_i2c_apps_clk_src cmd_rcgr 0x04000
 *
 * These were copied from mido (MSM8953) and were all wrong here:
 *
 *   AHB   0x01800008 -> real 0x01801008. The write went to an unrelated
 *         register, so the AHB interface clock was never enabled and the
 *         QUP3 register reads returned bus garbage.
 *   QUP3  0x01847024 -> real 0x01804020. This address was not a CBCR at all,
 *         so the core clock never came on and Q_STATE never reached VALID.
 *   VOTE  0x0180001c -> real 0x01845004. Writing bit 10 there did nothing to
 *         the BLSP1 AHB vote.
 *
 * With all three wrong, every I2C attempt failed no matter what the protocol
 * did -- which is exactly what the input test kept reporting.
 */
#define GCC_BASE                0x01800000UL
#define GCC_BLSP1_AHB_CBCR      (GCC_BASE + 0x01008)
#define GCC_QUP3_I2C_APPS_CBCR  (GCC_BASE + 0x04020)
#define GCC_QUP3_I2C_CMD_RCGR   (GCC_BASE + 0x04000)
#define GCC_APCS_CLK_VOTE       (GCC_BASE + 0x45004)
#define GCC_BLSP1_AHB_VOTE_BIT  (1u << 10)
#define GCC_CBCR_CLK_OFF        (1u << 31)

#define QUP_PA        0x078b7000u
#define Q_CONFIG      0x000
#define Q_STATE       0x004
#define Q_IO_MODE     0x008
#define Q_SW_RESET    0x00c
#define Q_OPER        0x018
#define Q_MX_OUT_CNT  0x100
#define Q_OUT_FIFO    0x110
#define Q_MX_WR_CNT   0x150
#define Q_MX_IN_CNT   0x200
#define Q_MX_RD_CNT   0x208
#define Q_IN_FIFO     0x218
#define Q_I2C_CLK     0x400
#define Q_I2C_STATUS  0x404
#define ST_VALID      (1u << 2)
#define OP_OUT_NOT_EMPTY (1u << 4)
#define OP_IN_NOT_EMPTY  (1u << 5)
#define I2C_ERR_MASK  0x38000fcu
#define T_START       (1u << 8)
#define T_STOP        (3u << 8)
#define T_REC         (4u << 8)

#define GT_ADDR       0x5d
#define GT_REG_CONFIG 0x8047
#define GT_REG_PRODUCT 0x8140
#define GT_REG_STATUS 0x814e
#define GT_REG_POINT0 0x814f

static uint32_t last_status, last_oper;

static uint64_t now(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static void delay_ms(unsigned ms)
{
	uint64_t end = now() + 19200ULL * ms;
	while (now() < end) {
		__asm__ volatile("yield");
	}
}

static inline uint32_t qrd(uintptr_t o) { return *(volatile uint32_t *)(QUP_PA + o); }
static inline void qwr(uintptr_t o, uint32_t v) { *(volatile uint32_t *)(QUP_PA + o) = v; }

static int qup_state(uint32_t s)
{
	uint64_t end = now() + 19200ULL * 10;
	while (now() < end) {
		uint32_t v = qrd(Q_STATE);
		if ((v & ST_VALID) && (v & 3) == s) {
			return 0;
		}
		if (v & ST_VALID) {
			qwr(Q_STATE, s);
		}
	}
	return -1;
}

static int qup_xfer(const uint16_t *tags, int ntags, uint8_t *in, int nread)
{
	qwr(Q_SW_RESET, 1);
	uint64_t end = now() + 19200ULL * 10;
	while (!(qrd(Q_STATE) & ST_VALID) && now() < end) {
	}
	if (qup_state(0)) {
		return -10;
	}
	qwr(Q_I2C_CLK, (3u << 8) | 21u);
	qwr(Q_MX_OUT_CNT, 0);
	qwr(Q_MX_WR_CNT, (uint32_t)ntags);
	qwr(Q_MX_IN_CNT, 0);
	qwr(Q_MX_RD_CNT, (uint32_t)nread);
	qwr(Q_CONFIG, (2u << 8) | 15u | (nread ? 0 : (1u << 7)));
	qwr(Q_IO_MODE, (1u << 14) | (1u << 15));
	qwr(Q_OPER, 0xff0);
	qwr(Q_I2C_STATUS, 0xfffffc);
	if (qup_state(1)) {
		return -11;
	}
	for (int i = 0; i < ntags; i += 2) {
		qwr(Q_OUT_FIFO, tags[i] | (i + 1 < ntags ? (uint32_t)tags[i + 1] << 16 : 0));
	}
	int got = 0;
	end = now() + 19200ULL * 20;
	while (now() < end) {
		last_status = qrd(Q_I2C_STATUS);
		last_oper = qrd(Q_OPER);
		if (last_status & I2C_ERR_MASK) {
			qup_state(0);
			return -3;
		}
		while (got < nread && (last_oper & OP_IN_NOT_EMPTY)) {
			uint32_t v = qrd(Q_IN_FIFO);
			in[got++] = (uint8_t)v;
			if (got < nread) {
				in[got++] = (uint8_t)(v >> 16);
			}
			last_oper = qrd(Q_OPER);
		}
		if (got >= nread && !(last_oper & OP_OUT_NOT_EMPTY) && !(last_status & (1u << 8))) {
			break;
		}
	}
	qup_state(0);
	return got < nread ? -4 : 0;
}

/* GT9xx: 16-bit big-endian register address, then read from the pointer. */
/* GT9xx: 16-bit big-endian register address, then read from the pointer. */
static int gt_read(uint16_t reg, uint8_t *buf, int n)
{
	uint16_t w[3] = {
		(uint16_t)(T_START | (GT_ADDR << 1)),
		(uint16_t)(reg >> 8),
		(uint16_t)(T_STOP | (reg & 0xff)),
	};
	int e = qup_xfer(w, 3, 0, 0);
	if (e) {
		return e;
	}
	/*
	 * One T_REC tag per byte. A single T_REC | n encodes only n & 0xff, because
	 * the tag is 16 bits wide and the opcode occupies the top half. Same bug as
	 * the kernel driver; the shim only ever reads 4-byte ids so it never showed
	 * here, but input_test() reads the point buffer and must not be a different
	 * protocol from the driver.
	 */
	if (n < 1 || n > 256) {
		return -20;
	}
	uint16_t r[257];
	r[0] = (uint16_t)(T_START | (GT_ADDR << 1) | 1);
	for (int i = 0; i < n; i++) {
		r[1 + i] = (uint16_t)(T_REC | (i + 1 == n ? 1u : 0u));
	}
	return qup_xfer(r, 1 + n, buf, n);
}

/*
 * Read the GT9xx product id and report whether the chip answered.
 * Used as the yes/no test for "is the touch controller alive right now".
 *
 * 0x8140 holds four ASCII characters (the DT says product-id "9111"), so a
 * real answer is printable and never all-0x00 or all-0xFF. An unpowered bus
 * reads 0xFF; a floating one reads 0x00. Both are rejected here, so a bad
 * read can never be mistaken for a working chip.
 */
static int gt_probe(uint8_t *pid)
{
	int i;
	for (i = 0; i < 4; i++) {
		pid[i] = 0;
	}
	if (gt_read(GT_REG_PRODUCT, pid, 4) != 0) {
		return -1;
	}
	if ((pid[0] == 0xff && pid[1] == 0xff && pid[2] == 0xff && pid[3] == 0xff) ||
	    (pid[0] == 0x00 && pid[1] == 0x00 && pid[2] == 0x00 && pid[3] == 0x00)) {
		return -2;
	}
	for (i = 0; i < 4; i++) {
		if (pid[i] < 0x20 || pid[i] > 0x7e) {
			return -3;
		}
	}
	return 0;
}

/*
 * Prepare the I2C clocks and the pads, and power the touch controller only if
 * it is not already alive.
 *
 * ORDER MATTERS, and it is the opposite of what this function used to do.
 *
 * It used to begin with two RPM LDO votes (L10 vdd_ana, L6 vcc_i2c). On 2026-11-15
 * the phone rebooted right after the RPM channel was reopened, with nothing
 * printed after "REOPEN: TX ST=2 RX ST=2" -- the next thing the code did was
 * vote, so the vote was blamed and both votes were switched off for good.
 *
 * The clock and pinmux addresses were wrong at the same time (see the GCC block
 * at the top of this file), so I2C could not have worked even with the rails up.
 * That means the reboot has never been isolated: it is equally consistent with
 * an arbiter violation on the vote, and with something else in that boot.
 *
 * So the votes are now LAST and CONDITIONAL:
 *
 *   1. enable the clocks and mux the pads -- no RPM traffic at all
 *   2. read the chip. If it answers, LK already powered it: stop, and this
 *      boot never touches the RPM.
 *   3. only if it does not answer, vote L10 + L6 and read again.
 *
 * A boot that already has the controller powered therefore cannot hit the
 * suspected failure at all, and a boot that does need the rails gets them
 * with the chip as its own proof that they arrived.
 *
 * The stage breadcrumb is written before the vote so a reboot during it is
 * identifiable from the next boot's LASTSTAGE.
 */
int
input_setup(void)
{
	uint8_t pid[4];
	int e = -1, e6 = -1, rc;
	int voted = 0;

	/* 1. Clocks and pads. Nothing here talks to the RPM. */
	*(volatile uint32_t *)GCC_APCS_CLK_VOTE |= GCC_BLSP1_AHB_VOTE_BIT;
	*(volatile uint32_t *)GCC_QUP3_I2C_APPS_CBCR |= 1u;
	delay_ms(2);
	*(volatile uint32_t *)TLMM_CFG(10) = 3u << 2;         /* blsp_i2c3 = func 3 */
	*(volatile uint32_t *)TLMM_CFG(11) = 3u << 2;
	*(volatile uint32_t *)TLMM_CFG(65) = 3u;              /* touch irq: input, pull-up */
	*(volatile uint32_t *)TLMM_CFG(85) = 3u;              /* vol+: input, pull-up */
	*(volatile uint32_t *)TLMM_CFG(64) = (1u << 9) | (1u << 6);  /* touch reset: output */

	/*
	 * Toggle reset unconditionally. A chip that is already running gets
	 * restarted; that costs ~250 ms and removes the whole question of whether
	 * the firmware was in a usable state after LK handed off.
	 */
	*(volatile uint32_t *)TLMM_IO(64) = 0;
	delay_ms(10);
	*(volatile uint32_t *)TLMM_IO(64) = 2;                /* release: fw boots ~200 ms */
	delay_ms(250);

	/* 2. Does the chip answer with no rails voted by us? */
	rc = gt_probe(pid);
	con_str("INPUT", rc == 0 ? "GT9xx answered without an RPM vote"
	    : "GT9xx silent; LK left it unpowered");
	if (rc == 0) {
		con_puts("  ID=");
		for (int i = 0; i < 4; i++) {
			con_putc(pid[i]);
		}
		con_putc('\n');
	}

	/* 3. Only now, and only if needed, ask the RPM. */
	if (rc != 0) {
		voted = 1;
#ifdef IMEM_STAGE
		*(volatile uint32_t *)(uintptr_t)IMEM_STAGE = 0x51;   /* about to vote */
#endif
		e = rpm_ldo_enable(10, 2850000, 40);          /* touch vdd_ana (2.85 V) */
		e6 = rpm_ldo_enable(6, 1800000, 40);          /* vcc_i2c (1.8 V) */
#ifdef IMEM_STAGE
		*(volatile uint32_t *)(uintptr_t)IMEM_STAGE = 0x52;   /* vote returned */
#endif
		delay_ms(250);
		rc = gt_probe(pid);
		con_str("INPUT", rc == 0 ? "GT9xx answered after the RPM vote"
		    : "GT9xx still silent after the RPM vote");
	}

	/*
	 * Report what the hardware actually did, not what was asked for.
	 *
	 * The old line printed one CLK ON/OFF for both branches OR-ed together, so
	 * a dead AHB vote and a dead core clock were indistinguishable -- and since
	 * both register addresses were wrong, both were dead, and the line still
	 * said something plausible.
	 *
	 * CLK_OFF (bit 31) is the read-only halt status. Read the AHB branch at its
	 * real CBCR, and the vote bit separately: a set vote with a halted branch
	 * means the vote did not reach the branch.
	 */
	uint32_t ahb = *(volatile uint32_t *)GCC_BLSP1_AHB_CBCR;
	uint32_t core = *(volatile uint32_t *)GCC_QUP3_I2C_APPS_CBCR;
	uint32_t vote = *(volatile uint32_t *)GCC_APCS_CLK_VOTE;
	con_puts("INPUT SETUP: VOTED=");
	con_dec((uint64_t)voted);
	con_puts(" L10 E=");
	con_dec((uint64_t)(int64_t)e);
	con_puts(" L6 E=");
	con_dec((uint64_t)(int64_t)e6);
	con_puts(" AHB=");
	con_puts((ahb & GCC_CBCR_CLK_OFF) ? "HALT" : "RUN");
	con_puts(" QUP3=");
	con_puts((core & GCC_CBCR_CLK_OFF) ? "HALT" : "RUN");
	con_puts(" VOTE=");
	con_puts((vote & GCC_BLSP1_AHB_VOTE_BIT) ? "1" : "0");
	con_puts(" PAD10=");
	con_hex((*(volatile uint32_t *)TLMM_CFG(10) >> 2) & 7u, 1);
	con_puts(" PAD11=");
	con_hex((*(volatile uint32_t *)TLMM_CFG(11) >> 2) & 7u, 1);
	con_putc('\n');
	/* A running I2C core clock is what input_test needs; say so loudly. */
	if (core & GCC_CBCR_CLK_OFF) {
		con_str("INPUT", "QUP3 clock still halted - I2C cannot work");
	}
	return e;
}

void
input_test(unsigned seconds)
{
	con_puts("\nINPUT TEST (Goodix GT9xx)\n");
	/*
	 * No SPMI probe for the L10 rail any more.
	 *
	 * This block used to find PMIC channel 0x149 and read its VREG status.
	 * 0x149 is not an LDO on this PMIC: the SPMI scan in the driver finds the
	 * PON slave at PPID 0x008, and the LDOs are addressed through the RPM, not
	 * by a fixed channel. Reading a wrong channel reports a rail as NOT OK
	 * whether or not it is up, so the line carried no information.
	 *
	 * input_setup() now reports the rail state it actually established, and
	 * gt_probe() reports whether the chip answers -- which is the only test
	 * that matters for touch. Both already ran before this function.
	 */
	delay_ms(250);

	/*
	 * Re-read the id through gt_probe(): it rejects the all-0x00 and all-0xFF
	 * answers an unpowered or floating bus returns, so ID=.... here means the
	 * chip really answered. A raw gt_read() printed whatever the bus held, which
	 * is how an unpowered controller could look identified.
	 */
	uint8_t pid[4] = { 0, 0, 0, 0 };
	int e = gt_probe(pid);
	con_puts(" GT9xx E=");
	con_dec((uint64_t)(int64_t)e);
	con_puts(" ID=");
	for (int i = 0; i < 4; i++) {
		con_putc(pid[i] >= 0x20 && pid[i] < 0x7f ? (char)pid[i] : '.');
	}
	con_puts(" ST=");
	con_hex(last_status, 8);
	con_putc('\n');

	uint8_t cfg[4] = { 0, 0, 0, 0 };
	if (gt_read(GT_REG_CONFIG + 1, cfg, 4) == 0) {
		unsigned mx = (unsigned)cfg[0] | ((unsigned)cfg[1] << 8);
		unsigned my = (unsigned)cfg[2] | ((unsigned)cfg[3] << 8);
		con_puts(" GT9xx RES ");
		con_dec(mx);
		con_putc('x');
		con_dec(my);
		con_putc('\n');
	}

	int pon = spmi_find_chan(0x008);
	con_puts(" PON CH=");
	con_dec((uint64_t)(int64_t)pon);
	con_puts("\n TOUCH THE SCREEN AND PRESS POWER / VOL+\n");

	uint64_t end = now() + 19200000ULL * seconds;
	unsigned lines = 0, points = 0;
	while (now() < end && lines < 30) {
		uint8_t rt = 0;
		if (pon >= 0) {
			spmi_read(pon, 0x10, &rt);
		}
		unsigned keys = (rt & 1) | ((rt & 2) ? 4 : 0) |
		    ((*(volatile uint32_t *)TLMM_IO(85) & 1u) ? 0 : 2);
		static unsigned last_keys = 0xff;
		if (keys != last_keys) {
			con_puts(" KEYS: PWR=");
			con_dec(keys & 1);
			con_puts(" VOL+=");
			con_dec((keys >> 1) & 1);
			con_puts(" VOL-=");
			con_dec((keys >> 2) & 1);
			con_putc('\n');
			last_keys = keys;
			lines++;
		}
		if (e == 0) {
			uint8_t st = 0;
			if (gt_read(GT_REG_STATUS, &st, 1) == 0 && (st & 0x80)) {
				unsigned n = st & 0x0f;
				uint8_t b[8 * 5];
				if (n > 5) {
					n = 5;
				}
				if (n && gt_read(GT_REG_POINT0, b, (int)(8 * n)) == 0) {
					con_puts(" TOUCH N=");
					con_dec(n);
					for (unsigned t = 0; t < n; t++) {
						const uint8_t *p = b + 8 * t;
						unsigned id = p[0] & 0x0f;
						int x = (int)((unsigned)p[1] | ((unsigned)p[2] << 8));
						int y = (int)((unsigned)p[3] | ((unsigned)p[4] << 8));
						con_puts(" [");
						con_dec(id);
						con_putc(' ');
						con_dec((uint64_t)(int64_t)x);
						con_putc(',');
						con_dec((uint64_t)(int64_t)y);
						con_puts("]");
					}
					con_putc('\n');
					points++;
					lines++;
				}
				/* acknowledge the latch */
				uint16_t w[3] = {
					(uint16_t)(T_START | (GT_ADDR << 1)),
					(uint16_t)(GT_REG_STATUS >> 8),
					(uint16_t)(T_STOP | (GT_REG_STATUS & 0xff)),
				};
				qup_xfer(w, 3, 0, 0);
			}
		}
		delay_ms(100);
	}
	con_puts("INPUT TEST DONE (points=");
	con_dec(points);
	con_puts(")\n");
}
