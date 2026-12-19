// SPDX-License-Identifier: GPL-2.0
/*
 * xmon.c - PUBGM (和平精英 1.39.13 / libUE4.so) kernel-side ESP reader.
 *
 * Build INTO the kernel (drivers/misc/xmon.c, CONFIG_XMON_READER=y, late_initcall),
 * not as an external module: the driver must not appear in /proc/modules,
 * and access_process_vm()/kallsyms are not exported to GKI modules.
 *
 * What it does (all reads are read-only, nothing is written into the game):
 *   1. XM_DISCOVER: walks FUObjectArray (575k objects) once, finds the live
 *      UWorld (class "World" with non-null PersistentLevel + GameState),
 *      reads ULevel::AActors, finds the local PlayerController (has
 *      PlayerCameraManager + AcknowledgedPawn).
 *   2. XM_POLL: every call walks PersistentLevel->AActors (a few hundred
 *      actors), resolves class names through GNames, picks live player pawns
 *      ("BP_PlayerPawn_*" / STExtraPlayerCharacter), reads position / HP /
 *      team / isAI / name and the local camera POV, returns everything to
 *      user space. User space does the world-to-screen math and drawing.
 *   3. XM_TOUCH: optional kernel-side touch injection through a virtual
 *      input device. Not needed for read-only ESP.
 *
 * Offsets below are for 1.39.13 (versionCode 16220), dumped and live-verified
 * on 2026-12-19. After a game update only the R_* / offset macros change.
 *
 * NOTE: the Kconfig symbol is XMON_READER, NOT XMON. CONFIG_XMON is an
 * existing PowerPC debugger option; selecting it on arm64 makes
 * drivers/tty/hvc/hvc_console.h include a non-existent <asm/xmon.h>.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/random.h>
#include <linux/string.h>
#include <linux/input.h>
#include <linux/ioctl.h>
#include <linux/mutex.h>

#include "xmon_uapi.h"

/* ======================= PUBGM 1.39.13 offsets (LIVE) ==================== */
#define R_GUOBJECTARRAY          0x17E8B480ULL
#define R_GNAMES                 0x176E6650ULL

#define FUOBJECT_ITEMS_OFF       0xC8          /* *(GUObjectArray+0xC8) -> FUObjectItem[] */
#define FUOBJECT_NUM_OFF         0x100         /* u32 NumElements */
#define FUOBJECT_MAX_OFF         0xFC          /* u32 MaxElements */
#define FUOBJECT_ITEM_SIZE       0x18

#define UOBJ_CLASS_PRIVATE       0x10
#define UOBJ_FNAME_INDEX         0x18

#define FNAME_BLOCK_SHIFT        14            /* index >> 14, block 0x4000 */
#define FNAME_ENTRY_STRING       0x0C

#define WORLD_PERSISTENT_LEVEL   0xB8
#define WORLD_GAMESTATE          0xAD8

#define LEVEL_AACTORS            0xA0          /* TArray<AActor*> ptr */
#define LEVEL_AACTORS_NUM        0xA8          /* int32 */

#define ACTOR_ROOT_COMPONENT     0x260
#define SCENECOMP_WORLD_TRANSL    0x200        /* ComponentToWorld(0x1F0)+Translation(0x10) */

#define PC_ACKNOWLEDGED_PAWN     0x660
#define PC_CAMERA_MANAGER        0x680

#define PCM_CACHE_POV_LOC        0x650         /* CameraCache(0x640)+POV(0x10)+Location(0) */
#define PCM_CACHE_POV_ROT        0x668         /* +Rotation(0x18) */
#define PCM_CACHE_POV_FOV        0x680         /* +FOV(0x30) */
#define PCM_CACHE_POV_ASPECT     0x6A8         /* +AspectRatio(0x58) */

#define CHAR_PLAYERNAME          0xAF8         /* FString */
#define CHAR_PLAYERKEY           0xB18         /* u32 */
#define CHAR_TEAMID              0xB78         /* s32 */
#define CHAR_BISAI               0xB94         /* u8 bit0 */
#define CHAR_HEALTH              0x1060        /* float */
#define CHAR_BDEAD               0x10E0        /* u8 bit0 */
#define CHAR_TEAMNUM             0x1138        /* u8 (not used for filtering) */
/* ========================================================================= */

#define XM_DEV_NAME   "hwtrace"
#define XM_BATCH      256
#define XM_CCACHE_SZ  1024
#define XM_MAX_ACTORS 8192

/* touch device geometry: adjust to your panel if you use XM_TOUCH */
#define XM_TDEV_NAME  "NVTCapacitiveTouchScreen"
#define XM_TDEV_MAXX  4095
#define XM_TDEV_MAXY  4095

struct xm_item { __u64 obj; __u64 a; __u64 b; };

static DEFINE_MUTEX(xm_lock);
static u32 xm_pid;
static u64 xm_base;
static u64 xm_gnames;
static u64 xm_world;
static u64 xm_pl;
static u64 xm_gs;
static s32 xm_lteam = -1;

struct xm_ccent { u64 cls; char name[48]; };
static struct xm_ccent xm_ccache[XM_CCACHE_SZ];

static struct input_dev *xm_tdev;
/* Default OFF: ESP needs no extra input device. Enable with kernel cmdline
 * "xmon.enable_touch=1" only after calibrating XM_TDEV_* for your panel. */
static bool xm_enable_touch;
module_param(xm_enable_touch, bool, 0444);
MODULE_PARM_DESC(xm_enable_touch, "register virtual touch device for XM_TOUCH");

/* ------------------------------ primitives ------------------------------- */
static struct task_struct *xm_get_task(u32 pid)
{
	struct task_struct *t;

	rcu_read_lock();
	t = pid_task(find_vpid(pid), PIDTYPE_PID);
	if (t)
		get_task_struct(t);
	rcu_read_unlock();
	return t;
}

static int xm_r(struct task_struct *t, u64 addr, void *buf, size_t n)
{
	int r;

	if (!addr)
		return -EIO;
	r = access_process_vm(t, (unsigned long)addr, buf, (int)n, FOLL_FORCE);
	return r == (int)n ? 0 : -EIO;
}

static int xm_u64(struct task_struct *t, u64 addr, u64 *v)
{
	return xm_r(t, addr, v, 8);
}

static int xm_u32(struct task_struct *t, u64 addr, u32 *v)
{
	return xm_r(t, addr, v, 4);
}

static int xm_s32(struct task_struct *t, u64 addr, s32 *v)
{
	return xm_r(t, addr, v, 4);
}

static int xm_u8(struct task_struct *t, u64 addr, u8 *v)
{
	return xm_r(t, addr, v, 1);
}

static int xm_f32(struct task_struct *t, u64 addr, float *v)
{
	u32 bits;
	int r = xm_r(t, addr, &bits, 4);

	if (!r)
		memcpy(v, &bits, 4);
	return r;
}

/* IEEE-754 bit comparisons keep floating-point instructions and compiler-rt
 * helpers out of arm64 kernel code compiled with -mgeneral-regs-only.
 * Positive finite floats have the same ordering as their unsigned bit values.
 */
static bool xm_camera_valid_bits(const u32 loc[3], u32 fov)
{
	u32 x = loc[0] & 0x7fffffffU;
	u32 y = loc[1] & 0x7fffffffU;
	u32 z = loc[2] & 0x7fffffffU;

	return fov > 0x41200000U && fov < 0x432a0000U && /* 10 < fov < 170 */
	       x < 0x7f800000U && y < 0x7f800000U && z < 0x7f800000U &&
	       (x > 0x3f800000U || y > 0x3f800000U || z > 0x3f800000U);
}

static inline bool xm_ptr(u64 v)
{
	return v >= 0x1000000000ULL && v < 0x800000000000ULL;
}

/* ---------------------------- FName resolution --------------------------- */
static int xm_fname(struct task_struct *t, u32 idx, char *out, int outsz)
{
	u32 blk = idx >> FNAME_BLOCK_SHIFT;
	u32 off = idx & ((1u << FNAME_BLOCK_SHIFT) - 1u);
	u64 chunk = 0, ent = 0;
	char tmp[64];
	int r;

	if (!xm_ptr(xm_gnames))
		return -EIO;
	r = xm_u64(t, xm_gnames + (u64)blk * 8, &chunk);
	if (r || !xm_ptr(chunk))
		return -EIO;
	r = xm_u64(t, chunk + (u64)off * 8, &ent);
	if (r || !xm_ptr(ent))
		return -EIO;
	r = xm_r(t, ent + FNAME_ENTRY_STRING, tmp, sizeof(tmp) - 1);
	if (r)
		return r;
	tmp[sizeof(tmp) - 1] = 0;
	strscpy(out, tmp, outsz);
	return 0;
}

static void xm_ccache_clear(void)
{
	memset(xm_ccache, 0, sizeof(xm_ccache));
}

static int xm_class_name(struct task_struct *t, u64 obj, char *out, int outsz)
{
	u64 cls = 0;
	u32 idx = 0, h;
	char tmp[48];
	int r;

	if (xm_u64(t, obj + UOBJ_CLASS_PRIVATE, &cls) || !xm_ptr(cls))
		return -EIO;
	h = (u32)(((cls >> 4) ^ (cls >> 13)) & (XM_CCACHE_SZ - 1));
	if (xm_ccache[h].cls == cls && xm_ccache[h].name[0]) {
		strscpy(out, xm_ccache[h].name, outsz);
		return 0;
	}
	if (xm_u32(t, cls + UOBJ_FNAME_INDEX, &idx))
		return -EIO;
	r = xm_fname(t, idx, tmp, sizeof(tmp));
	if (r)
		return r;
	xm_ccache[h].cls = cls;
	strscpy(xm_ccache[h].name, tmp, sizeof(xm_ccache[h].name));
	strscpy(out, tmp, outsz);
	return 0;
}

/* UTF-16LE FString -> UTF-8 (BMP only; unpaired surrogates -> '?') */
static void xm_fstring(struct task_struct *t, u64 fstr, char *out, int outsz)
{
	u64 p = 0;
	s32 num = 0;
	u32 unum = 0;
	u16 w[32];
	int n, i, o = 0;

	if (outsz <= 0)
		return;
	out[0] = 0;
	if (xm_u64(t, fstr, &p) || xm_u32(t, fstr + 8, &unum))
		return;
	num = (s32)unum;
	if (!xm_ptr(p) || num <= 0)
		return;
	n = num - 1;
	if (n > 30)
		n = 30;
	if (n > (int)(sizeof(w) / sizeof(w[0])))
		n = sizeof(w) / sizeof(w[0]);
	if (xm_r(t, p, w, (size_t)n * 2))
		return;
	for (i = 0; i < n && o < outsz - 4; i++) {
		u16 c = w[i];

		if (c == 0)
			break;
		if (c < 0x80) {
			out[o++] = (char)c;
		} else if (c < 0x800) {
			out[o++] = (char)(0xC0 | (c >> 6));
			out[o++] = (char)(0x80 | (c & 0x3F));
		} else if (c >= 0xD800 && c <= 0xDFFF) {
			out[o++] = '?';
		} else {
			out[o++] = (char)(0xE0 | (c >> 12));
			out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
			out[o++] = (char)(0x80 | (c & 0x3F));
		}
	}
	out[o] = 0;
}

static bool xm_is_player_pawn(const char *cn)
{
	if (!cn || !cn[0])
		return false;
	return strstr(cn, "PlayerPawn") || strstr(cn, "PlayerCharacter") ||
	       strstr(cn, "STExtraPlayerCharacter") ||
	       strstr(cn, "STExtraBaseCharacter");
}

static bool xm_is_player_controller(const char *cn)
{
	/* BP_PlayerController_CG039_C, STExtraPlayerController, ... */
	return cn && strstr(cn, "PlayerController") && !strstr(cn, "Lobby");
}

/* --------------------------- discovery / polling ------------------------- */
static void xm_find_controller(struct task_struct *t, u64 actors, u32 an,
			       u64 *ctrl, u64 *pawn, u64 *pcm)
{
	u32 k;
	char cn[48];

	*ctrl = *pawn = *pcm = 0;
	if (!xm_ptr(actors) || !an || an > XM_MAX_ACTORS)
		return;
	for (k = 0; k < an; k++) {
		u64 a = 0, c = 0, p = 0;

		if (xm_u64(t, actors + (u64)k * 8, &a) || !xm_ptr(a))
			continue;
		if (xm_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!xm_is_player_controller(cn))
			continue;
		if (xm_u64(t, a + PC_CAMERA_MANAGER, &c) || !xm_ptr(c))
			continue;
		xm_u64(t, a + PC_ACKNOWLEDGED_PAWN, &p);
		*ctrl = a;
		*pawn = p;
		*pcm = c;
		if (xm_ptr(p))
			break;
	}
}

static int xm_discover(struct task_struct *t, u64 base, struct xm_world *w)
{
	u64 gu = base + R_GUOBJECTARRAY;
	u64 items = 0, gnames = 0;
	u32 n = 0, i;
	struct xm_item *batch;
	u64 world = 0, pl = 0, gs = 0, actors = 0;
	u32 an = 0;

	memset(w, 0, sizeof(*w));

	if (xm_u64(t, base + R_GNAMES, &gnames) || !xm_ptr(gnames))
		return -EIO;
	xm_gnames = gnames;
	xm_ccache_clear();

	if (xm_u64(t, gu + FUOBJECT_ITEMS_OFF, &items) || !xm_ptr(items))
		return -EIO;
	if (xm_u32(t, gu + FUOBJECT_NUM_OFF, &n) || !n || n > 2000000)
		return -EIO;

	batch = kmalloc_array(XM_BATCH, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;

	for (i = 0; i < n && !world; ) {
		u32 cnt = min_t(u32, XM_BATCH, n - i), j;
		char cn[48];

		if (xm_r(t, items + (u64)i * FUOBJECT_ITEM_SIZE, batch,
			 cnt * sizeof(*batch)))
			break;
		for (j = 0; j < cnt; j++) {
			u64 o = batch[j].obj, p = 0, g = 0;

			if (!xm_ptr(o))
				continue;
			if (xm_class_name(t, o, cn, sizeof(cn)))
				continue;
			if (strcmp(cn, "World") != 0)
				continue;
			if (xm_u64(t, o + WORLD_PERSISTENT_LEVEL, &p) ||
			    xm_u64(t, o + WORLD_GAMESTATE, &g))
				continue;
			if (xm_ptr(p) && xm_ptr(g)) {
				world = o;
				pl = p;
				gs = g;
				break;
			}
		}
		i += cnt;
		cond_resched();
	}
	kfree(batch);
	if (!world)
		return -ENOENT;

	if (xm_u64(t, pl + LEVEL_AACTORS, &actors) || !xm_ptr(actors))
		an = 0;
	else
		xm_u32(t, pl + LEVEL_AACTORS_NUM, &an);

	xm_world = world;
	xm_pl = pl;
	xm_gs = gs;

	w->world = world;
	w->persistent_level = pl;
	w->gamestate = gs;
	w->num_actors = an;
	w->status = 0;

	{
		u64 ctrl = 0, pawn = 0, pcm = 0;
		s32 team = -1;

		xm_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
		if (xm_ptr(pawn))
			xm_s32(t, pawn + CHAR_TEAMID, &team);
		w->controller = ctrl;
		w->local_pawn = pawn;
		w->local_team = team;
		xm_lteam = team;
	}
	return 0;
}

static int xm_fill_frame(struct task_struct *t, struct xm_frame *fr)
{
	u64 actors = 0, ctrl = 0, pawn = 0, pcm = 0;
	u32 an = 0, k;
	char cn[48];

	if (!xm_pl)
		return -ENOENT;
	if (xm_u64(t, xm_pl + LEVEL_AACTORS, &actors) || !xm_ptr(actors))
		return -ENOENT;
	if (xm_u32(t, xm_pl + LEVEL_AACTORS_NUM, &an) || !an || an > XM_MAX_ACTORS)
		return -ENOENT;

	xm_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
	if (xm_ptr(pawn)) {
		s32 team = -1;

		if (!xm_s32(t, pawn + CHAR_TEAMID, &team))
			xm_lteam = team;
	} else {
		xm_lteam = -1;
	}

	/* camera POV (verified live: FOV 80.0, rot yaw -90, loc behind pawn) */
	if (xm_ptr(pcm)) {
		u32 loc[3] = {0}, rot[3] = {0}, fov = 0, aspect = 0;
		u32 ok = 0;

		if (!xm_r(t, pcm + PCM_CACHE_POV_LOC, loc, sizeof(loc)) &&
		    !xm_r(t, pcm + PCM_CACHE_POV_ROT, rot, sizeof(rot)) &&
		    !xm_u32(t, pcm + PCM_CACHE_POV_FOV, &fov) &&
		    !xm_u32(t, pcm + PCM_CACHE_POV_ASPECT, &aspect)) {
			memcpy(fr->cam.loc, loc, sizeof(loc));
			memcpy(fr->cam.rot, rot, sizeof(rot));
			memcpy(&fr->cam.fov, &fov, sizeof(fov));
			memcpy(&fr->cam.aspect, &aspect, sizeof(aspect));
			if (xm_camera_valid_bits(loc, fov))
				ok = 1;
		}
		fr->cam.valid = ok;
	} else {
		fr->cam.valid = 0;
	}

	/* iterate actors, collect live player pawns */
	for (k = 0; k < an && fr->count < XM_MAX_ENT; k++) {
		u64 a = 0, root = 0;
		struct xm_ent *e;
		u32 key = 0, ev = 0;
		s32 team = 0;
		float hp = 0, pos[3] = {0};
		u8 ai = 0, dead = 0;

		if (xm_u64(t, actors + (u64)k * 8, &a) || !xm_ptr(a))
			continue;
		if (a == pawn)
			continue;
		if (xm_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!xm_is_player_pawn(cn))
			continue;

		if (xm_u64(t, a + ACTOR_ROOT_COMPONENT, &root) || !xm_ptr(root))
			continue;
		if (xm_r(t, root + SCENECOMP_WORLD_TRANSL, pos, sizeof(pos)))
			continue;

		xm_u32(t, a + CHAR_PLAYERKEY, &key);
		xm_s32(t, a + CHAR_TEAMID, &team);
		xm_f32(t, a + CHAR_HEALTH, &hp);
		xm_u8(t, a + CHAR_BISAI, &ai);
		xm_u8(t, a + CHAR_BDEAD, &dead);

		if (ai & 1)
			ev |= XM_FLAG_AI;
		if (dead & 1)
			ev |= XM_FLAG_DEAD;
		if (xm_lteam >= 0 && team == xm_lteam)
			ev |= XM_FLAG_LOCAL;

		e = &fr->ent[fr->count];
		e->actor = a;
		e->player_key = key;
		e->team = team;
		e->x = pos[0];
		e->y = pos[1];
		e->z = pos[2];
		e->hp = hp;
		e->flags = ev;
		xm_fstring(t, a + CHAR_PLAYERNAME, e->name, sizeof(e->name));
		fr->count++;
	}
	return 0;
}

/* ------------------------------ touch inject ----------------------------- */
static void xm_touch_send(s32 x, s32 y, s32 mode)
{
	if (!xm_tdev)
		return;
	if (x < 0) x = 0;
	if (x > XM_TDEV_MAXX) x = XM_TDEV_MAXX;
	if (y < 0) y = 0;
	if (y > XM_TDEV_MAXY) y = XM_TDEV_MAXY;

	switch (mode) {
	case 0: /* release */
		input_event(xm_tdev, EV_ABS, ABS_MT_SLOT, 0);
		input_event(xm_tdev, EV_ABS, ABS_MT_TRACKING_ID, -1);
		input_event(xm_tdev, EV_SYN, SYN_REPORT, 0);
		break;
	case 1: /* down */
		input_event(xm_tdev, EV_ABS, ABS_MT_SLOT, 0);
		input_event(xm_tdev, EV_ABS, ABS_MT_TRACKING_ID,
			    (s32)(get_random_u32() & 0x7fff));
		input_event(xm_tdev, EV_ABS, ABS_MT_POSITION_X, x);
		input_event(xm_tdev, EV_ABS, ABS_MT_POSITION_Y, y);
		input_event(xm_tdev, EV_ABS, ABS_MT_PRESSURE, 80);
		input_event(xm_tdev, EV_SYN, SYN_REPORT, 0);
		break;
	case 2: /* move, finger stays down */
		input_event(xm_tdev, EV_ABS, ABS_MT_POSITION_X, x);
		input_event(xm_tdev, EV_ABS, ABS_MT_POSITION_Y, y);
		input_event(xm_tdev, EV_SYN, SYN_REPORT, 0);
		break;
	case 3: /* tap */
		xm_touch_send(x, y, 1);
		udelay(8000);
		xm_touch_send(x, y, 0);
		break;
	default:
		break;
	}
}

static int __init xm_touch_init(void)
{
	struct input_dev *d = input_allocate_device();

	if (!d)
		return -ENOMEM;
	/* set this to your panel's real name from /proc/bus/input/devices */
	d->name = XM_TDEV_NAME;
	d->id.bustype = BUS_I2C;
	d->id.vendor = 0x04f3;
	d->id.product = 0x2f0a;
	__set_bit(EV_ABS, d->evbit);
	__set_bit(EV_SYN, d->evbit);
	input_set_abs_params(d, ABS_MT_SLOT, 0, 9, 0, 0);
	input_set_abs_params(d, ABS_MT_TRACKING_ID, 0, 65535, 0, 0);
	input_set_abs_params(d, ABS_MT_POSITION_X, 0, XM_TDEV_MAXX, 0, 0);
	input_set_abs_params(d, ABS_MT_POSITION_Y, 0, XM_TDEV_MAXY, 0, 0);
	input_set_abs_params(d, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(d, ABS_MT_PRESSURE, 0, 255, 0, 0);
	xm_tdev = d;
	return input_register_device(d);
}

/* --------------------------------- ioctl --------------------------------- */
static long xm_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	long ret = 0;

	switch (cmd) {
	case XM_SET_TARGET: {
		struct xm_target tg;
		struct task_struct *t;

		if (copy_from_user(&tg, u, sizeof(tg)))
			return -EFAULT;
		if (!tg.pid || !tg.base || (tg.base & 0xfff) || !xm_ptr(tg.base))
			return -EINVAL;
		t = xm_get_task(tg.pid);
		if (!t)
			return -ESRCH;
		mutex_lock(&xm_lock);
		xm_ccache_clear();
		xm_pid = tg.pid;
		xm_base = tg.base;
		xm_gnames = 0;
		xm_world = xm_pl = xm_gs = 0;
		xm_lteam = -1;
		ret = xm_u64(t, xm_base + R_GNAMES, &xm_gnames);
		if (!ret && !xm_ptr(xm_gnames))
			ret = -EIO;
		mutex_unlock(&xm_lock);
		put_task_struct(t);
		return ret;
	}
	case XM_RESET:
		mutex_lock(&xm_lock);
		xm_pid = 0;
		xm_base = 0;
		xm_gnames = 0;
		xm_world = xm_pl = xm_gs = 0;
		xm_lteam = -1;
		xm_ccache_clear();
		mutex_unlock(&xm_lock);
		return 0;
	case XM_DISCOVER: {
		struct xm_world w;
		struct task_struct *t;

		memset(&w, 0, sizeof(w));
		mutex_lock(&xm_lock);
		if (!xm_pid) {
			w.status = -ENOENT;
			ret = -ENOENT;
		} else {
			t = xm_get_task(xm_pid);
			if (!t) {
				w.status = -ESRCH;
				ret = -ESRCH;
			} else {
				ret = xm_discover(t, xm_base, &w);
				put_task_struct(t);
				if (ret && !w.status)
					w.status = ret;
			}
		}
		mutex_unlock(&xm_lock);
		if (copy_to_user(u, &w, sizeof(w)) && !ret)
			ret = -EFAULT;
		return ret;
	}
	case XM_POLL: {
		struct xm_frame *fr;
		struct task_struct *t;

		fr = kzalloc(sizeof(*fr), GFP_KERNEL);
		if (!fr)
			return -ENOMEM;
		mutex_lock(&xm_lock);
		if (!xm_pid || !xm_world) {
			ret = -ENOENT;
		} else {
			t = xm_get_task(xm_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = xm_fill_frame(t, fr);
				put_task_struct(t);
			}
		}
		mutex_unlock(&xm_lock);
		if (!ret && copy_to_user(u, fr, sizeof(*fr)))
			ret = -EFAULT;
		kfree(fr);
		return ret;
	}
	case XM_TOUCH: {
		struct xm_touch tt;

		if (copy_from_user(&tt, u, sizeof(tt)))
			return -EFAULT;
		if (!xm_tdev)
			return -ENODEV;
		mutex_lock(&xm_lock);
		xm_touch_send(tt.x, tt.y, tt.down);
		mutex_unlock(&xm_lock);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations xm_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = xm_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = xm_ioctl,
#endif
};

static struct miscdevice xm_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = XM_DEV_NAME,
	.fops = &xm_fops,
	.mode = 0666,
};

static int __init xm_init(void)
{
	int ret;

	if (xm_enable_touch) {
		ret = xm_touch_init();
		if (ret)
			pr_err("xmon: touch init failed: %d\n", ret);
	}
	ret = misc_register(&xm_misc);
	if (ret) {
		pr_err("xmon: misc_register failed: %d\n", ret);
		return ret;
	}
	return 0;
}

static void __exit xm_exit(void)
{
	misc_deregister(&xm_misc);
	if (xm_tdev)
		input_unregister_device(xm_tdev);
}

late_initcall(xm_init);
module_exit(xm_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("xmon - internal UE4 reader");
