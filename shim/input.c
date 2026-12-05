/*
 * ugg input bring-up (shim): safe clock/pad/power setup and interactive
 * touch + key probe for Redmi Note 5A Prime (MSM8940 / PMI8937).
 *
 * Verified hardware facts from ugg's own live device tree (device-dumps/dt)
 * and mainline drivers/clk/qcom/gcc-msm8917.c + pinctrl-msm8917.c:
 *   - BLSP1 QUP3 I2C @ 0x078b7000 (qcom,i2c-msm-v2, 400 kHz from 19.2 MHz XO)
 *   - GCC base 0x01800000:
 *       APCS_CLOCK_BRANCH_ENA_VOTE = 0x01845004 (bit 10 = gcc_blsp1_ahb_clk)
 *       GCC_BLSP1_AHB_CBCR         = 0x01801008
 *       GCC_QUP3_I2C_CMD_RCGR      = 0x01804000 (CFG_RCGR = 0x01804004)
 *       GCC_QUP3_I2C_APPS_CBCR     = 0x01804020
 *   - TLMM pins (base 0x01000000):
 *       gpio10, gpio11 = blsp_i2c3 (function 3 on MSM8917/8937/8940)
 *       gpio47         = goodix,power_ldo-gpio (active high, output)
 *       gpio64         = touch reset (active low, output)
 *       gpio65         = touch irq (input, pull-up)
 *       gpio91 (0x5b)  = vol_up (active low, input, pull-up)
 *   - Two touch nodes exist in ugg's live DT on i2c@78b7000:
 *       focaltech@38   (720x1280, vdd=L10, vcc_i2c=L6)
 *       goodix@5d      (cfg-group0 720x1280 10-pt, power_ldo=gpio47, vdd_ana=L10, vcc_i2c=L6)
 *   - PM8937 PON @ PPID 0x008 (INT_RT_STS 0x10: bit0 KPDPWR, bit1 RESIN)
 *
 * Safety rules learned from rounds 23, 0106, and 0109:
 *   1. NEVER touch QUP3 registers (0x078b7000) while AHB or QUP3 CBCR has
 *      CLK_OFF (bit 31) set -- reading/writing an unclocked QUP hangs the bus.
 *   2. NEVER issue an RPM LDO vote automatically by default (UGG_ALLOW_RPM_VOTE=0):
 *      rpm_ldo_enable() reset the SoC in round 23, 0106, and 0109. Instead, read
 *      L6/L10 state read-only via SPMI observer, enable gpio47, and probe I2C.
 *   3. QUP I2C v1 read tag is ONE tag (T_REC | count) for 1..255 bytes (0=256),
 *      NOT one tag per byte (which asked for 256*(n-1)+1 bytes and broke 0109).
 */
#include <stdint.h>
#include "console.h"
#include "mido_compat.h"
#include "spmi.h"
#include "rpm.h"
#include "input.h"

#ifndef UGG_ALLOW_RPM_VOTE
#define UGG_ALLOW_RPM_VOTE 0
#endif

#define TLMM_CFG(n)  (TLMM_BASE + 0x1000u * (uint32_t)(n))
#define TLMM_IO(n)   (TLMM_BASE + 0x1000u * (uint32_t)(n) + 4u)

#define GCC_BASE                0x01800000UL
#define GCC_BLSP1_AHB_CBCR      (GCC_BASE + 0x01008)
#define GCC_QUP3_I2C_CMD_RCGR   (GCC_BASE + 0x04000)
#define GCC_QUP3_I2C_CFG_RCGR   (GCC_BASE + 0x04004)
#define GCC_QUP3_I2C_APPS_CBCR  (GCC_BASE + 0x04020)
#define GCC_APCS_CLK_VOTE       (GCC_BASE + 0x45004)
#define GCC_BLSP1_AHB_VOTE_BIT  (1u << 10)
#define GCC_CBCR_CLK_OFF        (1u << 31)

#define QUP_PA        0x078b7000u
#define Q_CONFIG      0x000
#define Q_STATE       0x004
#define Q_IO_MODE     0x008
#define Q_SW_RESET    0x00c
#define Q_OPER        0x018
#define Q_HW_VER      0x030
#define Q_MX_OUT_CNT  0x100
#define Q_OUT_FIFO    0x110
#define Q_MX_WR_CNT   0x150
#define Q_MX_IN_CNT   0x200
#define Q_MX_RD_CNT   0x208
#define Q_IN_FIFO     0x218
#define Q_I2C_CLK     0x400
#define Q_I2C_STATUS  0x404

#define ST_VALID         (1u << 2)
#define OP_OUT_NOT_EMPTY (1u << 4)
#define OP_IN_NOT_EMPTY  (1u << 5)
#define I2C_ERR_MASK     0x38000fcu
#define T_START          (1u << 8)
#define T_STOP           (3u << 8)
#define T_REC            (4u << 8)

#define FT_ADDR          0x38
#define GT_ADDR_5D       0x5d
#define GT_ADDR_14       0x14
#define GT_REG_CONFIG    0x8047
#define GT_REG_PRODUCT   0x8140
#define GT_REG_STATUS    0x814e
#define GT_REG_POINT0    0x814f

#define GPIO_TS_PWR      47u
#define GPIO_TS_RST      64u
#define GPIO_TS_IRQ      65u
#define GPIO_VOL_UP      91u

enum touch_kind {
	TOUCH_NONE = 0,
	TOUCH_GOODIX = 1,
	TOUCH_FOCALTECH = 2,
};

static uint32_t last_status, last_oper;
static int g_clks_ok;
static int g_touch_kind;
static uint8_t g_touch_addr;

static uint64_t now(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static void delay_us(unsigned us)
{
	uint64_t end = now() + (19200ULL * us) / 1000ULL;
	while (now() < end) {
		__asm__ volatile("yield");
	}
}

static void delay_ms(unsigned ms)
{
	uint64_t end = now() + 19200ULL * ms;
	while (now() < end) {
		__asm__ volatile("yield");
	}
}

static inline void stage_mark(uint32_t v)
{
#ifdef IMEM_STAGE
	*(volatile uint32_t *)(uintptr_t)IMEM_STAGE = v;
#else
	(void)v;
#endif
}

static inline uint32_t qrd(uintptr_t o) { return *(volatile uint32_t *)(QUP_PA + o); }
static inline void qwr(uintptr_t o, uint32_t v) { *(volatile uint32_t *)(QUP_PA + o) = v; }

static int qup_state(uint32_t s)
{
	uint64_t end = now() + 19200ULL * 10;
	while (now() < end) {
		uint32_t v = qrd(Q_STATE);
		if ((v & ST_VALID) && (v & 3u) == s) {
			return 0;
		}
		if (v & ST_VALID) {
			qwr(Q_STATE, s);
		}
		delay_us(10);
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
	/* 19.2 MHz XO -> 400 kHz: fs_div = (19.2M/400k)/2 - 3 = 21, hs_div = 3 */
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
			return (last_status & (1u << 3)) ? -2 : -3;
		}
		while (got < nread && (qrd(Q_OPER) & OP_IN_NOT_EMPTY)) {
			uint32_t v = qrd(Q_IN_FIFO);
			in[got++] = (uint8_t)v;
			if (got < nread) {
				in[got++] = (uint8_t)(v >> 16);
			}
		}
		if (got >= nread && !(last_oper & OP_OUT_NOT_EMPTY) && !(last_status & (1u << 8))) {
			break;
		}
	}
	qup_state(0);
	return got < nread ? -4 : 0;
}

/* QUP I2C v1 read: ONE T_REC tag carrying count (1..255; 0 means 256). */
static int gt_read_addr(uint8_t addr, uint16_t reg, uint8_t *buf, int n)
{
	if (n < 1 || n > 255) {
		return -20;
	}
	uint16_t w[3] = {
		(uint16_t)(T_START | ((unsigned)addr << 1)),
		(uint16_t)(reg >> 8),
		(uint16_t)(T_STOP | (reg & 0xff)),
	};
	int e = qup_xfer(w, 3, 0, 0);
	if (e) {
		return e;
	}
	uint16_t r[2] = {
		(uint16_t)(T_START | ((unsigned)addr << 1) | 1u),
		(uint16_t)(T_REC | (unsigned)n),
	};
	return qup_xfer(r, 2, buf, n);
}

static int gt_write_byte(uint8_t addr, uint16_t reg, uint8_t val)
{
	uint16_t w[4] = {
		(uint16_t)(T_START | ((unsigned)addr << 1)),
		(uint16_t)(reg >> 8),
		(uint16_t)(reg & 0xff),
		(uint16_t)(T_STOP | val),
	};
	return qup_xfer(w, 4, 0, 0);
}

static int ft_read(uint8_t reg, uint8_t *buf, int n)
{
	if (n < 1 || n > 255) {
		return -20;
	}
	uint16_t w[2] = {
		(uint16_t)(T_START | (FT_ADDR << 1)),
		(uint16_t)(T_STOP | reg),
	};
	int e = qup_xfer(w, 2, 0, 0);
	if (e) {
		return e;
	}
	uint16_t r[2] = {
		(uint16_t)(T_START | (FT_ADDR << 1) | 1u),
		(uint16_t)(T_REC | (unsigned)n),
	};
	return qup_xfer(r, 2, buf, n);
}

static int gt_probe_addr(uint8_t addr, uint8_t *pid)
{
	for (int i = 0; i < 4; i++) {
		pid[i] = 0;
	}
	int e = gt_read_addr(addr, GT_REG_PRODUCT, pid, 4);
	if (e != 0) {
		return e;
	}
	if ((pid[0] == 0xff && pid[1] == 0xff && pid[2] == 0xff && pid[3] == 0xff) ||
	    (pid[0] == 0x00 && pid[1] == 0x00 && pid[2] == 0x00 && pid[3] == 0x00)) {
		return -21;
	}
	for (int i = 0; i < 4; i++) {
		if (pid[i] < 0x20 || pid[i] > 0x7e) {
			return -22;
		}
	}
	return 0;
}

static void ldo_diag(const char *name, uint32_t ppid)
{
	int ch = spmi_find_chan(ppid);
	uint8_t st = 0, en = 0, v1 = 0, v2 = 0;
	if (ch >= 0) {
		spmi_read(ch, 0x08, &st);
		spmi_read(ch, 0x46, &en);
		spmi_read(ch, 0x40, &v1);
		spmi_read(ch, 0x41, &v2);
	}
	con_puts(name);
	con_puts(" CH=");
	con_dec((uint64_t)(int64_t)ch);
	con_puts(" ST=");
	con_hex(st, 2);
	con_puts(" EN=");
	con_hex(en, 2);
	con_puts(" V=");
	con_hex(v1, 2);
	con_hex(v2, 2);
	con_putc('\n');
}

static void probe_touch_chips(void)
{
	static const uint32_t funcs[2] = { 3u, 2u };
	g_touch_kind = TOUCH_NONE;
	g_touch_addr = 0;

	for (int fi = 0; fi < 2 && g_touch_kind == TOUCH_NONE; fi++) {
		uint32_t f = funcs[fi];
		*(volatile uint32_t *)TLMM_CFG(10) = f << 2;
		*(volatile uint32_t *)TLMM_CFG(11) = f << 2;
		delay_ms(2);

		/* Try Goodix @ 0x5d */
		uint8_t pid[4];
		int e5d = gt_probe_addr(GT_ADDR_5D, pid);
		if (e5d == 0) {
			g_touch_kind = TOUCH_GOODIX;
			g_touch_addr = GT_ADDR_5D;
			con_puts(" TOUCH: GOODIX@5D F");
			con_dec(f);
			con_puts(" ID=");
			for (int i = 0; i < 4; i++) {
				con_putc((char)pid[i]);
			}
			con_putc('\n');
			return;
		}

		/* Try Goodix @ 0x14 */
		int e14 = gt_probe_addr(GT_ADDR_14, pid);
		if (e14 == 0) {
			g_touch_kind = TOUCH_GOODIX;
			g_touch_addr = GT_ADDR_14;
			con_puts(" TOUCH: GOODIX@14 F");
			con_dec(f);
			con_puts(" ID=");
			for (int i = 0; i < 4; i++) {
				con_putc((char)pid[i]);
			}
			con_putc('\n');
			return;
		}

		/* Try FocalTech @ 0x38 */
		uint8_t ft[2] = { 0, 0 };
		int eft = ft_read(0xa3, ft, 1);
		if (eft == 0 && ft[0] != 0x00 && ft[0] != 0xff) {
			(void)ft_read(0xa8, ft + 1, 1);
			g_touch_kind = TOUCH_FOCALTECH;
			g_touch_addr = FT_ADDR;
			con_puts(" TOUCH: FT@38 F");
			con_dec(f);
			con_puts(" A3=");
			con_hex(ft[0], 2);
			con_puts(" A8=");
			con_hex(ft[1], 2);
			con_putc('\n');
			return;
		}

		con_puts(" PROBE F");
		con_dec(f);
		con_puts(": 5D=");
		con_dec((uint64_t)(int64_t)e5d);
		con_puts(" 14=");
		con_dec((uint64_t)(int64_t)e14);
		con_puts(" 38=");
		con_dec((uint64_t)(int64_t)eft);
		con_puts(" ST=");
		con_hex(last_status, 8);
		con_putc('\n');
	}

	/* Leave pads on func 3 (blsp_i2c3 per pinctrl-msm8917.c). */
	*(volatile uint32_t *)TLMM_CFG(10) = 3u << 2;
	*(volatile uint32_t *)TLMM_CFG(11) = 3u << 2;
}

int
input_setup(void)
{
	g_clks_ok = 0;
	g_touch_kind = TOUCH_NONE;

	/* Step 0x50: read-only PMIC LDO status (never writes SPMI or RPM). */
	stage_mark(0x50);
	ldo_diag(" L6 ", 0x145);
	ldo_diag(" L10", 0x149);

#if UGG_ALLOW_RPM_VOTE
	stage_mark(0x5a);
	(void)rpm_ldo_enable(10, 2850000, 40);
	(void)rpm_ldo_enable(6, 1800000, 40);
	stage_mark(0x5b);
	delay_ms(20);
	ldo_diag(" L10*", 0x149);
#endif

	/* Step 0x51: enable GCC BLSP1 AHB + QUP3 I2C clocks (MSM8917/8937/8940). */
	stage_mark(0x51);
	*(volatile uint32_t *)GCC_APCS_CLK_VOTE |= GCC_BLSP1_AHB_VOTE_BIT;
	/* Ensure QUP3 I2C RCG is on XO (19.2 MHz, div 1) and updated. */
	*(volatile uint32_t *)GCC_QUP3_I2C_CFG_RCGR = 0u;
	*(volatile uint32_t *)GCC_QUP3_I2C_CMD_RCGR |= 1u;
	for (int i = 0; i < 1000 && (*(volatile uint32_t *)GCC_QUP3_I2C_CMD_RCGR & 1u); i++) {
		delay_us(1);
	}
	*(volatile uint32_t *)GCC_QUP3_I2C_APPS_CBCR |= 1u;
	delay_ms(2);

	uint32_t ahb = *(volatile uint32_t *)GCC_BLSP1_AHB_CBCR;
	uint32_t core = *(volatile uint32_t *)GCC_QUP3_I2C_APPS_CBCR;
	uint32_t rcgr = *(volatile uint32_t *)GCC_QUP3_I2C_CMD_RCGR;
	con_puts(" CLK AHB=");
	con_hex(ahb, 8);
	con_puts(" QUP3=");
	con_hex(core, 8);
	con_puts(" RCG=");
	con_hex(rcgr, 8);
	con_putc('\n');

	if ((ahb | core) & GCC_CBCR_CLK_OFF) {
		con_str("INPUT", "QUP3/AHB clock halted - NOT touching QUP");
		stage_mark(0x54);
		return -1;
	}
	g_clks_ok = 1;

	/* Step 0x52: TLMM pads, external touch LDO gpio47, reset sequence. */
	stage_mark(0x52);
	/* goodix,power_ldo-gpio = gpio 47, active high */
	*(volatile uint32_t *)TLMM_CFG(GPIO_TS_PWR) = (1u << 9) | (3u << 6);
	*(volatile uint32_t *)TLMM_IO(GPIO_TS_PWR) = 2u;
	delay_ms(10);

	/* vol_up = gpio 91 (0x5b in ugg DT), active low */
	*(volatile uint32_t *)TLMM_CFG(GPIO_VOL_UP) = 3u;

	/* Drive IRQ (gpio 65) low during reset so Goodix selects addr 0x5d. */
	*(volatile uint32_t *)TLMM_CFG(GPIO_TS_RST) = (1u << 9) | (3u << 6);
	*(volatile uint32_t *)TLMM_CFG(GPIO_TS_IRQ) = (1u << 9) | (1u << 6);
	*(volatile uint32_t *)TLMM_IO(GPIO_TS_IRQ) = 0u;
	*(volatile uint32_t *)TLMM_IO(GPIO_TS_RST) = 0u;
	delay_ms(15);
	*(volatile uint32_t *)TLMM_IO(GPIO_TS_RST) = 2u;   /* release reset */
	delay_ms(60);
	/* Switch IRQ back to input with pull-up, wait for touch fw boot. */
	*(volatile uint32_t *)TLMM_CFG(GPIO_TS_IRQ) = 3u;
	delay_ms(200);

	/* Step 0x53: read QUP HW ver and probe both Goodix and FocalTech. */
	stage_mark(0x53);
	con_puts(" QUP VER=");
	con_hex(qrd(Q_HW_VER), 8);
	con_puts(" IO=");
	con_hex(qrd(Q_IO_MODE), 8);
	con_putc('\n');

	probe_touch_chips();

	stage_mark(0x54);
	return g_touch_kind != TOUCH_NONE ? 0 : -2;
}

void
input_test(unsigned seconds)
{
	con_puts("\n=== UGG TOUCH + KEY TEST ===\n");
	if (!g_clks_ok) {
		con_puts(" CLOCKS OFF - SKIPPING TOUCH LOOP\n");
	}
	if (g_touch_kind == TOUCH_GOODIX) {
		uint8_t cfg[5] = { 0, 0, 0, 0, 0 };
		if (gt_read_addr(g_touch_addr, GT_REG_CONFIG + 1, cfg, 5) == 0) {
			unsigned mx = (unsigned)cfg[0] | ((unsigned)cfg[1] << 8);
			unsigned my = (unsigned)cfg[2] | ((unsigned)cfg[3] << 8);
			con_puts(" GT RES=");
			con_dec(mx);
			con_putc('x');
			con_dec(my);
			con_puts(" PTS=");
			con_dec(cfg[4]);
			con_putc('\n');
		}
	}

	int pon = spmi_find_chan(0x008);
	con_puts(" PON CH=");
	con_dec((uint64_t)(int64_t)pon);
	con_puts(" VOL+ GPIO91=");
	con_dec(*(volatile uint32_t *)TLMM_IO(GPIO_VOL_UP) & 1u);
	con_puts(" IRQ65=");
	con_dec(*(volatile uint32_t *)TLMM_IO(GPIO_TS_IRQ) & 1u);
	con_putc('\n');
	con_puts(" TOUCH SCREEN / PRESS KEYS NOW...\n");

	uint64_t end = now() + 19200000ULL * seconds;
	unsigned lines = 0, points = 0;
	unsigned last_keys = 0xff;
	uint8_t last_ft_n = 0xff;

	while (now() < end && lines < 24) {
		uint8_t rt = 0;
		if (pon >= 0) {
			spmi_read(pon, 0x10, &rt);
		}
		unsigned keys = (rt & 1u) | ((rt & 2u) ? 4u : 0u) |
		    ((*(volatile uint32_t *)TLMM_IO(GPIO_VOL_UP) & 1u) ? 0u : 2u);
		if (keys != last_keys) {
			con_puts(" KEYS: PWR=");
			con_dec(keys & 1u);
			con_puts(" VOL+=");
			con_dec((keys >> 1) & 1u);
			con_puts(" VOL-=");
			con_dec((keys >> 2) & 1u);
			con_putc('\n');
			last_keys = keys;
			lines++;
		}

		if (g_touch_kind == TOUCH_GOODIX) {
			uint8_t st = 0;
			if (gt_read_addr(g_touch_addr, GT_REG_STATUS, &st, 1) == 0 && (st & 0x80)) {
				unsigned n = st & 0x0f;
				uint8_t b[8 * 5];
				if (n > 5) {
					n = 5;
				}
				if (n && gt_read_addr(g_touch_addr, GT_REG_POINT0, b, (int)(8 * n)) == 0) {
					con_puts(" GT N=");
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
				(void)gt_write_byte(g_touch_addr, GT_REG_STATUS, 0);
			}
		} else if (g_touch_kind == TOUCH_FOCALTECH) {
			uint8_t b[16];
			if (ft_read(0x02, b, 13) == 0) {
				uint8_t n = b[0] & 0x0f;
				if (n != last_ft_n && (n > 0 || last_ft_n != 0xff)) {
					con_puts(" FT N=");
					con_dec(n);
					for (int t = 0; t < n && t < 2; t++) {
						const uint8_t *p = b + 1 + 6 * t;
						unsigned ev = p[0] >> 6;
						unsigned x = ((p[0] & 0xfu) << 8) | p[1];
						unsigned id = p[2] >> 4;
						unsigned y = ((p[2] & 0xfu) << 8) | p[3];
						con_puts(" [");
						con_dec(id);
						con_puts(" E");
						con_dec(ev);
						con_putc(' ');
						con_dec(x);
						con_putc(',');
						con_dec(y);
						con_puts("]");
					}
					con_putc('\n');
					if (n) {
						points++;
					}
					lines++;
					last_ft_n = n;
				}
			}
		}
		delay_ms(80);
	}
	con_puts("INPUT TEST DONE (points=");
	con_dec(points);
	con_puts(")\n");
}
