// SPDX-License-Identifier: GPL-2.0
/*
 * Internal read-only UE4 memory inspection helper (built into the kernel).
 * Offsets are supplied by the privileged userspace client via EXT_SET_OFFSETS.
 *
 * This file is compiled unconditionally as obj-y; it has no Kconfig symbol
 * so it does not appear in /proc/config.gz.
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
#include <linux/ioctl.h>
#include <linux/mutex.h>

#include "ext_diag.h"

/* Runtime-configurable offsets (defaults match PUBGM 1.39.13 / 16220). */
static struct ext_offsets ext_ofs = {
	.r_guobjects = 0x17E8B480u,
	.r_gnames = 0x176E6650u,
	.fuobject_items = 0xC8u,
	.fuobject_num = 0x100u,
	.uobj_class_private = 0x10u,
	.uobj_fname_index = 0x18u,
	.fname_block_shift = 14u,
	.fname_entry_string = 0x0Cu,
	.world_persistent_level = 0xB8u,
	.world_gamestate = 0xAD8u,
	.level_aactors = 0xA0u,
	.level_aactors_num = 0xA8u,
	.actor_root_component = 0x260u,
	.scenecomp_world_transl = 0x200u,
	.pc_acknowledged_pawn = 0x660u,
	.pc_camera_manager = 0x680u,
	.pcm_pov_loc = 0x650u,
	.pcm_pov_rot = 0x668u,
	.pcm_pov_fov = 0x680u,
	.pcm_pov_aspect = 0x6A8u,
	.char_playername = 0xAF8u,
	.char_playerkey = 0xB18u,
	.char_teamid = 0xB78u,
	.char_bisai = 0xB94u,
	.char_health = 0x1060u,
	.char_bdead = 0x10E0u,
};

#define R_GUOBJECTARRAY        ((u64)ext_ofs.r_guobjects)
#define R_GNAMES               ((u64)ext_ofs.r_gnames)
#define FUOBJECT_ITEMS_OFF     (ext_ofs.fuobject_items)
#define FUOBJECT_NUM_OFF       (ext_ofs.fuobject_num)
#define UOBJ_CLASS_PRIVATE     (ext_ofs.uobj_class_private)
#define UOBJ_FNAME_INDEX       (ext_ofs.uobj_fname_index)
#define FNAME_BLOCK_SHIFT      (ext_ofs.fname_block_shift)
#define FNAME_ENTRY_STRING     (ext_ofs.fname_entry_string)
#define WORLD_PERSISTENT_LEVEL (ext_ofs.world_persistent_level)
#define WORLD_GAMESTATE        (ext_ofs.world_gamestate)
#define LEVEL_AACTORS          (ext_ofs.level_aactors)
#define LEVEL_AACTORS_NUM      (ext_ofs.level_aactors_num)
#define ACTOR_ROOT_COMPONENT   (ext_ofs.actor_root_component)
#define SCENECOMP_WORLD_TRANSL (ext_ofs.scenecomp_world_transl)
#define PC_ACKNOWLEDGED_PAWN   (ext_ofs.pc_acknowledged_pawn)
#define PC_CAMERA_MANAGER      (ext_ofs.pc_camera_manager)
#define PCM_CACHE_POV_LOC      (ext_ofs.pcm_pov_loc)
#define PCM_CACHE_POV_ROT      (ext_ofs.pcm_pov_rot)
#define PCM_CACHE_POV_FOV      (ext_ofs.pcm_pov_fov)
#define PCM_CACHE_POV_ASPECT   (ext_ofs.pcm_pov_aspect)
#define CHAR_PLAYERNAME        (ext_ofs.char_playername)
#define CHAR_PLAYERKEY         (ext_ofs.char_playerkey)
#define CHAR_TEAMID            (ext_ofs.char_teamid)
#define CHAR_BISAI             (ext_ofs.char_bisai)
#define CHAR_HEALTH            (ext_ofs.char_health)
#define CHAR_BDEAD             (ext_ofs.char_bdead)
#define FUOBJECT_ITEM_SIZE     0x18

#define EXT_DEV_NAME   "msm_diag"
#define EXT_BATCH      256
#define EXT_CCACHE_SZ  1024
#define EXT_MAX_ACTORS 8192

struct ext_item { __u64 obj; __u64 a; __u64 b; };

static DEFINE_MUTEX(ext_lock);
static u32 ext_pid;
static u64 ext_base;
static u64 ext_gnames;
static u64 ext_world;
static u64 ext_pl;
static u64 ext_gs;
static s32 ext_lteam = -1;

struct ext_ccent { u64 cls; char name[48]; };
static struct ext_ccent ext_ccache[EXT_CCACHE_SZ];


/* ------------------------------ primitives ------------------------------- */
static struct task_struct *ext_get_task(u32 pid)
{
	struct task_struct *t;

	rcu_read_lock();
	t = pid_task(find_vpid(pid), PIDTYPE_PID);
	if (t)
		get_task_struct(t);
	rcu_read_unlock();
	return t;
}

static int ext_r(struct task_struct *t, u64 addr, void *buf, size_t n)
{
	int r;

	if (!addr)
		return -EIO;
	r = access_process_vm(t, (unsigned long)addr, buf, (int)n, FOLL_FORCE);
	return r == (int)n ? 0 : -EIO;
}

static int ext_u64(struct task_struct *t, u64 addr, u64 *v)
{
	return ext_r(t, addr, v, 8);
}

static int ext_u32(struct task_struct *t, u64 addr, u32 *v)
{
	return ext_r(t, addr, v, 4);
}

static int ext_s32(struct task_struct *t, u64 addr, s32 *v)
{
	return ext_r(t, addr, v, 4);
}

static int ext_u8(struct task_struct *t, u64 addr, u8 *v)
{
	return ext_r(t, addr, v, 1);
}

static int ext_f32(struct task_struct *t, u64 addr, float *v)
{
	u32 bits;
	int r = ext_r(t, addr, &bits, 4);

	if (!r)
		memcpy(v, &bits, 4);
	return r;
}

/* IEEE-754 bit comparisons keep floating-point instructions and compiler-rt
 * helpers out of arm64 kernel code compiled with -mgeneral-regs-only.
 * Positive finite floats have the same ordering as their unsigned bit values.
 */
static bool ext_camera_valid_bits(const u32 loc[3], u32 fov)
{
	u32 x = loc[0] & 0x7fffffffU;
	u32 y = loc[1] & 0x7fffffffU;
	u32 z = loc[2] & 0x7fffffffU;

	return fov > 0x41200000U && fov < 0x432a0000U && /* 10 < fov < 170 */
	       x < 0x7f800000U && y < 0x7f800000U && z < 0x7f800000U &&
	       (x > 0x3f800000U || y > 0x3f800000U || z > 0x3f800000U);
}

static inline bool ext_ptr(u64 v)
{
	return v >= 0x1000000000ULL && v < 0x800000000000ULL;
}

/* ---------------------------- FName resolution --------------------------- */
static int ext_fname(struct task_struct *t, u32 idx, char *out, int outsz)
{
	u32 blk = idx >> FNAME_BLOCK_SHIFT;
	u32 off = idx & ((1u << FNAME_BLOCK_SHIFT) - 1u);
	u64 chunk = 0, ent = 0;
	char tmp[64];
	int r;

	if (!ext_ptr(ext_gnames))
		return -EIO;
	r = ext_u64(t, ext_gnames + (u64)blk * 8, &chunk);
	if (r || !ext_ptr(chunk))
		return -EIO;
	r = ext_u64(t, chunk + (u64)off * 8, &ent);
	if (r || !ext_ptr(ent))
		return -EIO;
	r = ext_r(t, ent + FNAME_ENTRY_STRING, tmp, sizeof(tmp) - 1);
	if (r)
		return r;
	tmp[sizeof(tmp) - 1] = 0;
	strscpy(out, tmp, outsz);
	return 0;
}

static void ext_ccache_clear(void)
{
	memset(ext_ccache, 0, sizeof(ext_ccache));
}

static int ext_class_name(struct task_struct *t, u64 obj, char *out, int outsz)
{
	u64 cls = 0;
	u32 idx = 0, h;
	char tmp[48];
	int r;

	if (ext_u64(t, obj + UOBJ_CLASS_PRIVATE, &cls) || !ext_ptr(cls))
		return -EIO;
	h = (u32)(((cls >> 4) ^ (cls >> 13)) & (EXT_CCACHE_SZ - 1));
	if (ext_ccache[h].cls == cls && ext_ccache[h].name[0]) {
		strscpy(out, ext_ccache[h].name, outsz);
		return 0;
	}
	if (ext_u32(t, cls + UOBJ_FNAME_INDEX, &idx))
		return -EIO;
	r = ext_fname(t, idx, tmp, sizeof(tmp));
	if (r)
		return r;
	ext_ccache[h].cls = cls;
	strscpy(ext_ccache[h].name, tmp, sizeof(ext_ccache[h].name));
	strscpy(out, tmp, outsz);
	return 0;
}

/* UTF-16LE FString -> UTF-8 (BMP only; unpaired surrogates -> '?') */
static void ext_fstring(struct task_struct *t, u64 fstr, char *out, int outsz)
{
	u64 p = 0;
	s32 num = 0;
	u32 unum = 0;
	u16 w[32];
	int n, i, o = 0;

	if (outsz <= 0)
		return;
	out[0] = 0;
	if (ext_u64(t, fstr, &p) || ext_u32(t, fstr + 8, &unum))
		return;
	num = (s32)unum;
	if (!ext_ptr(p) || num <= 0)
		return;
	n = num - 1;
	if (n > 30)
		n = 30;
	if (n > (int)(sizeof(w) / sizeof(w[0])))
		n = sizeof(w) / sizeof(w[0]);
	if (ext_r(t, p, w, (size_t)n * 2))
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

static bool ext_is_player_pawn(const char *cn)
{
	if (!cn || !cn[0])
		return false;
	return strstr(cn, "PlayerPawn") || strstr(cn, "PlayerCharacter") ||
	       strstr(cn, "STExtraPlayerCharacter") ||
	       strstr(cn, "STExtraBaseCharacter");
}

static bool ext_is_player_controller(const char *cn)
{
	/* BP_PlayerController_CG039_C, STExtraPlayerController, ... */
	return cn && strstr(cn, "PlayerController") && !strstr(cn, "Lobby");
}

/* --------------------------- discovery / polling ------------------------- */
static void ext_find_controller(struct task_struct *t, u64 actors, u32 an,
			       u64 *ctrl, u64 *pawn, u64 *pcm)
{
	u32 k;
	char cn[48];

	*ctrl = *pawn = *pcm = 0;
	if (!ext_ptr(actors) || !an || an > EXT_MAX_ACTORS)
		return;
	for (k = 0; k < an; k++) {
		u64 a = 0, c = 0, p = 0;

		if (ext_u64(t, actors + (u64)k * 8, &a) || !ext_ptr(a))
			continue;
		if (ext_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!ext_is_player_controller(cn))
			continue;
		if (ext_u64(t, a + PC_CAMERA_MANAGER, &c) || !ext_ptr(c))
			continue;
		ext_u64(t, a + PC_ACKNOWLEDGED_PAWN, &p);
		*ctrl = a;
		*pawn = p;
		*pcm = c;
		if (ext_ptr(p))
			break;
	}
}

static int ext_discover(struct task_struct *t, u64 base, struct ext_world *w)
{
	u64 gu = base + R_GUOBJECTARRAY;
	u64 items = 0, gnames = 0;
	u32 n = 0, i;
	struct ext_item *batch;
	u64 world = 0, pl = 0, gs = 0, actors = 0;
	u32 an = 0;

	memset(w, 0, sizeof(*w));

	if (ext_u64(t, base + R_GNAMES, &gnames) || !ext_ptr(gnames))
		return -EIO;
	ext_gnames = gnames;
	ext_ccache_clear();

	if (ext_u64(t, gu + FUOBJECT_ITEMS_OFF, &items) || !ext_ptr(items))
		return -EIO;
	if (ext_u32(t, gu + FUOBJECT_NUM_OFF, &n) || !n || n > 2000000)
		return -EIO;

	batch = kmalloc_array(EXT_BATCH, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;

	for (i = 0; i < n && !world; ) {
		u32 cnt = min_t(u32, EXT_BATCH, n - i), j;
		char cn[48];

		if (ext_r(t, items + (u64)i * FUOBJECT_ITEM_SIZE, batch,
			 cnt * sizeof(*batch)))
			break;
		for (j = 0; j < cnt; j++) {
			u64 o = batch[j].obj, p = 0, g = 0;

			if (!ext_ptr(o))
				continue;
			if (ext_class_name(t, o, cn, sizeof(cn)))
				continue;
			if (strcmp(cn, "World") != 0)
				continue;
			if (ext_u64(t, o + WORLD_PERSISTENT_LEVEL, &p) ||
			    ext_u64(t, o + WORLD_GAMESTATE, &g))
				continue;
			if (ext_ptr(p) && ext_ptr(g)) {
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

	if (ext_u64(t, pl + LEVEL_AACTORS, &actors) || !ext_ptr(actors))
		an = 0;
	else
		ext_u32(t, pl + LEVEL_AACTORS_NUM, &an);

	ext_world = world;
	ext_pl = pl;
	ext_gs = gs;

	w->world = world;
	w->persistent_level = pl;
	w->gamestate = gs;
	w->num_actors = an;
	w->status = 0;

	{
		u64 ctrl = 0, pawn = 0, pcm = 0;
		s32 team = -1;

		ext_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
		if (ext_ptr(pawn))
			ext_s32(t, pawn + CHAR_TEAMID, &team);
		w->controller = ctrl;
		w->local_pawn = pawn;
		w->local_team = team;
		ext_lteam = team;
	}
	return 0;
}

static int ext_fill_frame(struct task_struct *t, struct ext_frame *fr)
{
	u64 actors = 0, ctrl = 0, pawn = 0, pcm = 0;
	u32 an = 0, k;
	char cn[48];

	if (!ext_pl)
		return -ENOENT;
	if (ext_u64(t, ext_pl + LEVEL_AACTORS, &actors) || !ext_ptr(actors))
		return -ENOENT;
	if (ext_u32(t, ext_pl + LEVEL_AACTORS_NUM, &an) || !an || an > EXT_MAX_ACTORS)
		return -ENOENT;

	ext_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
	if (ext_ptr(pawn)) {
		s32 team = -1;

		if (!ext_s32(t, pawn + CHAR_TEAMID, &team))
			ext_lteam = team;
	} else {
		ext_lteam = -1;
	}

	/* camera POV (verified live: FOV 80.0, rot yaw -90, loc behind pawn) */
	if (ext_ptr(pcm)) {
		u32 loc[3] = {0}, rot[3] = {0}, fov = 0, aspect = 0;
		u32 ok = 0;

		if (!ext_r(t, pcm + PCM_CACHE_POV_LOC, loc, sizeof(loc)) &&
		    !ext_r(t, pcm + PCM_CACHE_POV_ROT, rot, sizeof(rot)) &&
		    !ext_u32(t, pcm + PCM_CACHE_POV_FOV, &fov) &&
		    !ext_u32(t, pcm + PCM_CACHE_POV_ASPECT, &aspect)) {
			memcpy(fr->cam.loc, loc, sizeof(loc));
			memcpy(fr->cam.rot, rot, sizeof(rot));
			memcpy(&fr->cam.fov, &fov, sizeof(fov));
			memcpy(&fr->cam.aspect, &aspect, sizeof(aspect));
			if (ext_camera_valid_bits(loc, fov))
				ok = 1;
		}
		fr->cam.valid = ok;
	} else {
		fr->cam.valid = 0;
	}

	/* iterate actors, collect live player pawns */
	for (k = 0; k < an && fr->count < EXT_MAX_ENT; k++) {
		u64 a = 0, root = 0;
		struct ext_ent *e;
		u32 key = 0, ev = 0;
		s32 team = 0;
		float hp = 0, pos[3] = {0};
		u8 ai = 0, dead = 0;

		if (ext_u64(t, actors + (u64)k * 8, &a) || !ext_ptr(a))
			continue;
		if (a == pawn)
			continue;
		if (ext_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!ext_is_player_pawn(cn))
			continue;

		if (ext_u64(t, a + ACTOR_ROOT_COMPONENT, &root) || !ext_ptr(root))
			continue;
		if (ext_r(t, root + SCENECOMP_WORLD_TRANSL, pos, sizeof(pos)))
			continue;

		ext_u32(t, a + CHAR_PLAYERKEY, &key);
		ext_s32(t, a + CHAR_TEAMID, &team);
		ext_f32(t, a + CHAR_HEALTH, &hp);
		ext_u8(t, a + CHAR_BISAI, &ai);
		ext_u8(t, a + CHAR_BDEAD, &dead);

		if (ai & 1)
			ev |= EXT_FLAG_AI;
		if (dead & 1)
			ev |= EXT_FLAG_DEAD;
		if (ext_lteam >= 0 && team == ext_lteam)
			ev |= EXT_FLAG_LOCAL;

		e = &fr->ent[fr->count];
		e->actor = a;
		e->player_key = key;
		e->team = team;
		e->x = pos[0];
		e->y = pos[1];
		e->z = pos[2];
		e->hp = hp;
		e->flags = ev;
		ext_fstring(t, a + CHAR_PLAYERNAME, e->name, sizeof(e->name));
		fr->count++;
	}
	return 0;
}

/* --------------------------------- ioctl --------------------------------- */
static long ext_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	long ret = 0;

	switch (cmd) {
	case EXT_SET_TARGET: {
		struct ext_target tg;
		struct task_struct *t;

		if (copy_from_user(&tg, u, sizeof(tg)))
			return -EFAULT;
		if (!tg.pid || !tg.base || (tg.base & 0xfff) || !ext_ptr(tg.base))
			return -EINVAL;
		t = ext_get_task(tg.pid);
		if (!t)
			return -ESRCH;
		mutex_lock(&ext_lock);
		ext_ccache_clear();
		ext_pid = tg.pid;
		ext_base = tg.base;
		ext_gnames = 0;
		ext_world = ext_pl = ext_gs = 0;
		ext_lteam = -1;
		ret = ext_u64(t, ext_base + R_GNAMES, &ext_gnames);
		if (!ret && !ext_ptr(ext_gnames))
			ret = -EIO;
		mutex_unlock(&ext_lock);
		put_task_struct(t);
		return ret;
	}
	case EXT_SET_OFFSETS: {
		struct ext_offsets o;

		if (copy_from_user(&o, u, sizeof(o)))
			return -EFAULT;
		if (!o.r_guobjects || !o.r_gnames ||
		    o.fname_block_shift < 8 || o.fname_block_shift > 20)
			return -EINVAL;
		mutex_lock(&ext_lock);
		ext_ofs = o;
		ext_ccache_clear();
		ext_gnames = 0;
		ext_world = ext_pl = ext_gs = 0;
		ext_lteam = -1;
		mutex_unlock(&ext_lock);
		return 0;
	}
	case EXT_RESET:
		mutex_lock(&ext_lock);
		ext_pid = 0;
		ext_base = 0;
		ext_gnames = 0;
		ext_world = ext_pl = ext_gs = 0;
		ext_lteam = -1;
		ext_ccache_clear();
		mutex_unlock(&ext_lock);
		return 0;
	case EXT_DISCOVER: {
		struct ext_world w;
		struct task_struct *t;

		memset(&w, 0, sizeof(w));
		mutex_lock(&ext_lock);
		if (!ext_pid) {
			w.status = -ENOENT;
			ret = -ENOENT;
		} else {
			t = ext_get_task(ext_pid);
			if (!t) {
				w.status = -ESRCH;
				ret = -ESRCH;
			} else {
				ret = ext_discover(t, ext_base, &w);
				put_task_struct(t);
				if (ret && !w.status)
					w.status = ret;
			}
		}
		mutex_unlock(&ext_lock);
		if (copy_to_user(u, &w, sizeof(w)) && !ret)
			ret = -EFAULT;
		return ret;
	}
	case EXT_POLL: {
		struct ext_frame *fr;
		struct task_struct *t;

		fr = kzalloc(sizeof(*fr), GFP_KERNEL);
		if (!fr)
			return -ENOMEM;
		mutex_lock(&ext_lock);
		if (!ext_pid || !ext_world) {
			ret = -ENOENT;
		} else {
			t = ext_get_task(ext_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = ext_fill_frame(t, fr);
				put_task_struct(t);
			}
		}
		mutex_unlock(&ext_lock);
		if (!ret && copy_to_user(u, fr, sizeof(*fr)))
			ret = -EFAULT;
		kfree(fr);
		return ret;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations ext_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = ext_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ext_ioctl,
#endif
};

static struct miscdevice ext_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = EXT_DEV_NAME,
	.fops = &ext_fops,
	.mode = 0666,
};

static int __init ext_init(void)
{
	int ret;

	ret = misc_register(&ext_misc);
	if (ret) {
		return ret;
	}
	return 0;
}

static void __exit ext_exit(void)
{
	misc_deregister(&ext_misc);
}

late_initcall(ext_init);
module_exit(ext_exit);

MODULE_LICENSE("GPL");
