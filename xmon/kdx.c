// SPDX-License-Identifier: GPL-2.0
/*
 * Internal read-only UE4 memory inspection helper (built into the kernel).
 * Offsets are supplied by the privileged userspace client via KDX_SET_OFFSETS.
 *
 * This file is compiled unconditionally as obj-y; it has no Kconfig symbol
 * so it does not appear in /proc/config.gz.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cred.h>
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
#include <linux/device.h>
#include <linux/mmap_lock.h>
#include <linux/sched/signal.h>
#include <linux/dcache.h>
#include <linux/jiffies.h>
#include <linux/uidgid.h>

#include "kdx.h"

/* Runtime-configurable offsets (defaults match PUBGM 1.39.13 / 16220). */
static struct kdx_offsets kdx_ofs = {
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
	.char_mesh = 0x658u,
	.mesh_bone_array = 0x858u,
	.mesh_bone_stride = 0x30u,
	.mesh_bone_trans = 0x10u,
	.mesh_component_to_world = 0x1F0u,
	.mesh_skeletal_mesh = 0x828u,
	.skeletal_raw_bone_info = 0x220u,
};

#define R_GUOBJECTARRAY        ((u64)kdx_ofs.r_guobjects)
#define R_GNAMES               ((u64)kdx_ofs.r_gnames)
#define FUOBJECT_ITEMS_OFF     (kdx_ofs.fuobject_items)
#define FUOBJECT_NUM_OFF       (kdx_ofs.fuobject_num)
#define UOBJ_CLASS_PRIVATE     (kdx_ofs.uobj_class_private)
#define UOBJ_FNAME_INDEX       (kdx_ofs.uobj_fname_index)
#define FNAME_BLOCK_SHIFT      (kdx_ofs.fname_block_shift)
#define FNAME_ENTRY_STRING     (kdx_ofs.fname_entry_string)
#define WORLD_PERSISTENT_LEVEL (kdx_ofs.world_persistent_level)
#define WORLD_GAMESTATE        (kdx_ofs.world_gamestate)
#define LEVEL_AACTORS          (kdx_ofs.level_aactors)
#define LEVEL_AACTORS_NUM      (kdx_ofs.level_aactors_num)
#define ACTOR_ROOT_COMPONENT   (kdx_ofs.actor_root_component)
#define SCENECOMP_WORLD_TRANSL (kdx_ofs.scenecomp_world_transl)
#define PC_ACKNOWLEDGED_PAWN   (kdx_ofs.pc_acknowledged_pawn)
#define PC_CAMERA_MANAGER      (kdx_ofs.pc_camera_manager)
#define PCM_CACHE_POV_LOC      (kdx_ofs.pcm_pov_loc)
#define PCM_CACHE_POV_ROT      (kdx_ofs.pcm_pov_rot)
#define PCM_CACHE_POV_FOV      (kdx_ofs.pcm_pov_fov)
#define PCM_CACHE_POV_ASPECT   (kdx_ofs.pcm_pov_aspect)
#define CHAR_PLAYERNAME        (kdx_ofs.char_playername)
#define CHAR_PLAYERKEY         (kdx_ofs.char_playerkey)
#define CHAR_TEAMID            (kdx_ofs.char_teamid)
#define CHAR_BISAI             (kdx_ofs.char_bisai)
#define CHAR_HEALTH            (kdx_ofs.char_health)
#define CHAR_BDEAD             (kdx_ofs.char_bdead)
#define CHAR_MESH              (kdx_ofs.char_mesh)
#define MESH_BONE_ARRAY        (kdx_ofs.mesh_bone_array)
#define MESH_BONE_STRIDE       (kdx_ofs.mesh_bone_stride)
#define MESH_BONE_TRANS        (kdx_ofs.mesh_bone_trans)
#define MESH_COMPONENT_TO_WORLD (kdx_ofs.mesh_component_to_world)
#define MESH_SKELETAL_MESH     (kdx_ofs.mesh_skeletal_mesh)
#define SKELETAL_RAW_BONE_INFO (kdx_ofs.skeletal_raw_bone_info)
#define FUOBJECT_ITEM_SIZE     0x18

#define KDX_DEV_NAME   "nvmem"
#define KDX_BATCH      256
#define KDX_CCACHE_SZ  1024
#define KDX_MAX_ACTORS 8192
#define KDX_APP_UID    10363
#define KDX_APP_GID    10349
#define KDX_TARGET_COMM "com.tencent.tmg"
#define KDX_TARGET_COMM2 "MainThread-UE4"
#define KDX_NODE_NAME  "ashmem7c4e2a91"
#define KDX_CLASS_NAME "kdx"

struct kdx_item { __u64 obj; __u64 a; __u64 b; };

static DEFINE_MUTEX(kdx_lock);
static u32 kdx_pid;
static u64 kdx_base;
static u64 kdx_gnames;
static u64 kdx_world;
static u64 kdx_pl;
static u64 kdx_gs;
static s32 kdx_lteam = -1;

struct kdx_ccent { u64 cls; char name[48]; };
static struct kdx_ccent kdx_ccache[KDX_CCACHE_SZ];
static struct class *kdx_class;
static struct device *kdx_device;
static unsigned long kdx_next_scan;


/* ------------------------------ primitives ------------------------------- */
static struct task_struct *kdx_get_task(u32 pid)
{
	struct task_struct *t;

	rcu_read_lock();
	t = pid_task(find_vpid(pid), PIDTYPE_PID);
	if (t)
		get_task_struct(t);
	rcu_read_unlock();
	return t;
}

static int kdx_r(struct task_struct *t, u64 addr, void *buf, size_t n)
{
	int r;

	if (!addr)
		return -EIO;
	r = access_process_vm(t, (unsigned long)addr, buf, (int)n, FOLL_FORCE);
	return r == (int)n ? 0 : -EIO;
}

static int kdx_u64(struct task_struct *t, u64 addr, u64 *v)
{
	return kdx_r(t, addr, v, 8);
}

static int kdx_u32(struct task_struct *t, u64 addr, u32 *v)
{
	return kdx_r(t, addr, v, 4);
}

static int kdx_s32(struct task_struct *t, u64 addr, s32 *v)
{
	return kdx_r(t, addr, v, 4);
}

static int kdx_u8(struct task_struct *t, u64 addr, u8 *v)
{
	return kdx_r(t, addr, v, 1);
}

static int kdx_f32(struct task_struct *t, u64 addr, float *v)
{
	u32 bits;
	int r = kdx_r(t, addr, &bits, 4);

	if (!r)
		memcpy(v, &bits, 4);
	return r;
}

/* IEEE-754 bit comparisons keep floating-point instructions and compiler-rt
 * helpers out of arm64 kernel code compiled with -mgeneral-regs-only.
 * Positive finite floats have the same ordering as their unsigned bit values.
 */
static bool kdx_camera_valid_bits(const u32 loc[3], u32 fov)
{
	u32 x = loc[0] & 0x7fffffffU;
	u32 y = loc[1] & 0x7fffffffU;
	u32 z = loc[2] & 0x7fffffffU;

	return fov > 0x41200000U && fov < 0x432a0000U && /* 10 < fov < 170 */
	       x < 0x7f800000U && y < 0x7f800000U && z < 0x7f800000U &&
	       (x > 0x3f800000U || y > 0x3f800000U || z > 0x3f800000U);
}

static inline bool kdx_ptr(u64 v)
{
	return v >= 0x1000000000ULL && v < 0x800000000000ULL;
}

/* ---------------------------- FName resolution --------------------------- */
static int kdx_fname(struct task_struct *t, u32 idx, char *out, int outsz)
{
	u32 blk = idx >> FNAME_BLOCK_SHIFT;
	u32 off = idx & ((1u << FNAME_BLOCK_SHIFT) - 1u);
	u64 chunk = 0, ent = 0;
	char tmp[64];
	int r;

	if (!kdx_ptr(kdx_gnames))
		return -EIO;
	r = kdx_u64(t, kdx_gnames + (u64)blk * 8, &chunk);
	if (r || !kdx_ptr(chunk))
		return -EIO;
	r = kdx_u64(t, chunk + (u64)off * 8, &ent);
	if (r || !kdx_ptr(ent))
		return -EIO;
	r = kdx_r(t, ent + FNAME_ENTRY_STRING, tmp, sizeof(tmp) - 1);
	if (r)
		return r;
	tmp[sizeof(tmp) - 1] = 0;
	strscpy(out, tmp, outsz);
	return 0;
}

static void kdx_ccache_clear(void)
{
	memset(kdx_ccache, 0, sizeof(kdx_ccache));
}

static int kdx_class_name(struct task_struct *t, u64 obj, char *out, int outsz)
{
	u64 cls = 0;
	u32 idx = 0, h;
	char tmp[48];
	int r;

	if (kdx_u64(t, obj + UOBJ_CLASS_PRIVATE, &cls) || !kdx_ptr(cls))
		return -EIO;
	h = (u32)(((cls >> 4) ^ (cls >> 13)) & (KDX_CCACHE_SZ - 1));
	if (kdx_ccache[h].cls == cls && kdx_ccache[h].name[0]) {
		strscpy(out, kdx_ccache[h].name, outsz);
		return 0;
	}
	if (kdx_u32(t, cls + UOBJ_FNAME_INDEX, &idx))
		return -EIO;
	r = kdx_fname(t, idx, tmp, sizeof(tmp));
	if (r)
		return r;
	kdx_ccache[h].cls = cls;
	strscpy(kdx_ccache[h].name, tmp, sizeof(kdx_ccache[h].name));
	strscpy(out, tmp, outsz);
	return 0;
}

/* UTF-16LE FString -> UTF-8 (BMP only; unpaired surrogates -> '?') */
static void kdx_fstring(struct task_struct *t, u64 fstr, char *out, int outsz)
{
	u64 p = 0;
	s32 num = 0;
	u32 unum = 0;
	u16 w[32];
	int n, i, o = 0;

	if (outsz <= 0)
		return;
	out[0] = 0;
	if (kdx_u64(t, fstr, &p) || kdx_u32(t, fstr + 8, &unum))
		return;
	num = (s32)unum;
	if (!kdx_ptr(p) || num <= 0)
		return;
	n = num - 1;
	if (n > 30)
		n = 30;
	if (n > (int)(sizeof(w) / sizeof(w[0])))
		n = sizeof(w) / sizeof(w[0]);
	if (kdx_r(t, p, w, (size_t)n * 2))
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

static bool kdx_is_player_pawn(const char *cn)
{
	if (!cn || !cn[0])
		return false;
	return strstr(cn, "PlayerPawn") || strstr(cn, "PlayerCharacter") ||
	       strstr(cn, "STExtraPlayerCharacter") ||
	       strstr(cn, "STExtraBaseCharacter");
}

static bool kdx_is_player_controller(const char *cn)
{
	/* BP_PlayerController_CG039_C, STExtraPlayerController, ... */
	return cn && strstr(cn, "PlayerController") && !strstr(cn, "Lobby");
}

/* --------------------------- discovery / polling ------------------------- */
static void kdx_find_controller(struct task_struct *t, u64 actors, u32 an,
			       u64 *ctrl, u64 *pawn, u64 *pcm)
{
	u32 k;
	char cn[48];

	*ctrl = *pawn = *pcm = 0;
	if (!kdx_ptr(actors) || !an || an > KDX_MAX_ACTORS)
		return;
	for (k = 0; k < an; k++) {
		u64 a = 0, c = 0, p = 0;

		if (kdx_u64(t, actors + (u64)k * 8, &a) || !kdx_ptr(a))
			continue;
		if (kdx_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!kdx_is_player_controller(cn))
			continue;
		if (kdx_u64(t, a + PC_CAMERA_MANAGER, &c) || !kdx_ptr(c))
			continue;
		kdx_u64(t, a + PC_ACKNOWLEDGED_PAWN, &p);
		*ctrl = a;
		*pawn = p;
		*pcm = c;
		if (kdx_ptr(p))
			break;
	}
}

static int kdx_discover(struct task_struct *t, u64 base, struct kdx_world *w)
{
	u64 gu = base + R_GUOBJECTARRAY;
	u64 items = 0, gnames = 0;
	u32 n = 0, i;
	struct kdx_item *batch;
	u64 world = 0, pl = 0, gs = 0, actors = 0;
	u32 an = 0;

	memset(w, 0, sizeof(*w));

	if (kdx_u64(t, base + R_GNAMES, &gnames) || !kdx_ptr(gnames))
		return -EIO;
	kdx_gnames = gnames;
	kdx_ccache_clear();

	if (kdx_u64(t, gu + FUOBJECT_ITEMS_OFF, &items) || !kdx_ptr(items))
		return -EIO;
	if (kdx_u32(t, gu + FUOBJECT_NUM_OFF, &n) || !n || n > 2000000)
		return -EIO;

	batch = kmalloc_array(KDX_BATCH, sizeof(*batch), GFP_KERNEL);
	if (!batch)
		return -ENOMEM;

	for (i = 0; i < n && !world; ) {
		u32 cnt = min_t(u32, KDX_BATCH, n - i), j;
		char cn[48];

		if (kdx_r(t, items + (u64)i * FUOBJECT_ITEM_SIZE, batch,
			 cnt * sizeof(*batch)))
			break;
		for (j = 0; j < cnt; j++) {
			u64 o = batch[j].obj, p = 0, g = 0;

			if (!kdx_ptr(o))
				continue;
			if (kdx_class_name(t, o, cn, sizeof(cn)))
				continue;
			if (strcmp(cn, "World") != 0)
				continue;
			if (kdx_u64(t, o + WORLD_PERSISTENT_LEVEL, &p) ||
			    kdx_u64(t, o + WORLD_GAMESTATE, &g))
				continue;
			if (kdx_ptr(p) && kdx_ptr(g)) {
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

	if (kdx_u64(t, pl + LEVEL_AACTORS, &actors) || !kdx_ptr(actors))
		an = 0;
	else
		kdx_u32(t, pl + LEVEL_AACTORS_NUM, &an);

	kdx_world = world;
	kdx_pl = pl;
	kdx_gs = gs;

	w->world = world;
	w->persistent_level = pl;
	w->gamestate = gs;
	w->num_actors = an;
	w->status = 0;

	{
		u64 ctrl = 0, pawn = 0, pcm = 0;
		s32 team = -1;

		kdx_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
		if (kdx_ptr(pawn))
			kdx_s32(t, pawn + CHAR_TEAMID, &team);
		w->controller = ctrl;
		w->local_pawn = pawn;
		w->local_team = team;
		kdx_lteam = team;
	}
	return 0;
}

static int kdx_fill_frame(struct task_struct *t, struct kdx_frame *fr)
{
	u64 actors = 0, ctrl = 0, pawn = 0, pcm = 0;
	u32 an = 0, k;
	char cn[48];

	if (!kdx_pl)
		return -ENOENT;
	if (kdx_u64(t, kdx_pl + LEVEL_AACTORS, &actors) || !kdx_ptr(actors))
		return -ENOENT;
	if (kdx_u32(t, kdx_pl + LEVEL_AACTORS_NUM, &an) || !an || an > KDX_MAX_ACTORS)
		return -ENOENT;

	kdx_find_controller(t, actors, an, &ctrl, &pawn, &pcm);
	if (kdx_ptr(pawn)) {
		s32 team = -1;

		if (!kdx_s32(t, pawn + CHAR_TEAMID, &team))
			kdx_lteam = team;
	} else {
		kdx_lteam = -1;
	}

	/* camera POV (verified live: FOV 80.0, rot yaw -90, loc behind pawn) */
	if (kdx_ptr(pcm)) {
		u32 loc[3] = {0}, rot[3] = {0}, fov = 0, aspect = 0;
		u32 ok = 0;

		if (!kdx_r(t, pcm + PCM_CACHE_POV_LOC, loc, sizeof(loc)) &&
		    !kdx_r(t, pcm + PCM_CACHE_POV_ROT, rot, sizeof(rot)) &&
		    !kdx_u32(t, pcm + PCM_CACHE_POV_FOV, &fov) &&
		    !kdx_u32(t, pcm + PCM_CACHE_POV_ASPECT, &aspect)) {
			memcpy(fr->cam.loc, loc, sizeof(loc));
			memcpy(fr->cam.rot, rot, sizeof(rot));
			memcpy(&fr->cam.fov, &fov, sizeof(fov));
			memcpy(&fr->cam.aspect, &aspect, sizeof(aspect));
			if (kdx_camera_valid_bits(loc, fov))
				ok = 1;
		}
		fr->cam.valid = ok;
	} else {
		fr->cam.valid = 0;
	}

	/* iterate actors, collect live player pawns */
	for (k = 0; k < an && fr->count < KDX_MAX_ENT; k++) {
		u64 a = 0, root = 0;
		struct kdx_ent *e;
		u32 key = 0, ev = 0;
		s32 team = 0;
		float hp = 0, pos[3] = {0};
		u8 ai = 0, dead = 0;

		if (kdx_u64(t, actors + (u64)k * 8, &a) || !kdx_ptr(a))
			continue;
		if (a == pawn)
			continue;
		if (kdx_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!kdx_is_player_pawn(cn))
			continue;

		if (kdx_u64(t, a + ACTOR_ROOT_COMPONENT, &root) || !kdx_ptr(root))
			continue;
		if (kdx_r(t, root + SCENECOMP_WORLD_TRANSL, pos, sizeof(pos)))
			continue;

		kdx_u32(t, a + CHAR_PLAYERKEY, &key);
		kdx_s32(t, a + CHAR_TEAMID, &team);
		kdx_f32(t, a + CHAR_HEALTH, &hp);
		kdx_u8(t, a + CHAR_BISAI, &ai);
		kdx_u8(t, a + CHAR_BDEAD, &dead);

		if (ai & 1)
			ev |= KDX_FLAG_AI;
		if (dead & 1)
			ev |= KDX_FLAG_DEAD;
		if (kdx_lteam >= 0 && team == kdx_lteam)
			ev |= KDX_FLAG_LOCAL;

		e = &fr->ent[fr->count];
		e->actor = a;
		e->player_key = key;
		e->team = team;
		e->x = pos[0];
		e->y = pos[1];
		e->z = pos[2];
		e->hp = hp;
		e->flags = ev;
		kdx_fstring(t, a + CHAR_PLAYERNAME, e->name, sizeof(e->name));
		fr->count++;
	}
	return 0;
}

/* ---------------------- world hazards / ground loot ---------------------- */

static bool kdx_icontains(const char *s, const char *needle)
{
	size_t n;

	if (!s || !needle)
		return false;
	n = strlen(needle);
	if (!n)
		return true;
	for (; *s; s++) {
		size_t i;

		for (i = 0; i < n; i++) {
			char a = s[i], b = needle[i];

			if (!a)
				return false;
			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (b >= 'A' && b <= 'Z')
				b = (char)(b - 'A' + 'a');
			if (a != b)
				break;
		}
		if (i == n)
			return true;
	}
	return false;
}

static int kdx_hazard_kind(const char *cn)
{
	if (!kdx_icontains(cn, "grenade") && !kdx_icontains(cn, "projectile") &&
	    !kdx_icontains(cn, "throw") && !kdx_icontains(cn, "molotov") &&
	    !kdx_icontains(cn, "flashbang") && !kdx_icontains(cn, "frag") &&
	    !kdx_icontains(cn, "bomb"))
		return -1;
	if (kdx_icontains(cn, "smoke"))
		return 1;
	if (kdx_icontains(cn, "molotov") || kdx_icontains(cn, "incendiary") ||
	    kdx_icontains(cn, "fire"))
		return 2;
	if (kdx_icontains(cn, "flash"))
		return 3;
	if (kdx_icontains(cn, "grenade") || kdx_icontains(cn, "frag") ||
	    kdx_icontains(cn, "projectile") || kdx_icontains(cn, "throw"))
		return 0;
	return 4;
}

static int kdx_loot_kind(const char *cn)
{
	if (kdx_icontains(cn, "weapon") || kdx_icontains(cn, "rifle") ||
	    kdx_icontains(cn, "pistol") || kdx_icontains(cn, "shotgun") ||
	    kdx_icontains(cn, "sniper") || kdx_icontains(cn, "gun"))
		return 1;
	if (kdx_icontains(cn, "ammo") || kdx_icontains(cn, "bullet"))
		return 2;
	if (kdx_icontains(cn, "armor") || kdx_icontains(cn, "helmet") ||
	    kdx_icontains(cn, "vest") || kdx_icontains(cn, "backpack"))
		return 3;
	if (kdx_icontains(cn, "med") || kdx_icontains(cn, "firstaid") ||
	    kdx_icontains(cn, "pain") || kdx_icontains(cn, "energy") ||
	    kdx_icontains(cn, "heal") || kdx_icontains(cn, "drug") ||
	    kdx_icontains(cn, "boost") || kdx_icontains(cn, "adrenaline"))
		return 4;
	if (kdx_icontains(cn, "pickup") || kdx_icontains(cn, "item") ||
	    kdx_icontains(cn, "loot") || kdx_icontains(cn, "crate") ||
	    kdx_icontains(cn, "box") || kdx_icontains(cn, "attachment") ||
	    kdx_icontains(cn, "scope") || kdx_icontains(cn, "magazine") ||
	    kdx_icontains(cn, "muzzle") || kdx_icontains(cn, "grip") ||
	    kdx_icontains(cn, "stock"))
		return 0;
	return -1;
}

static int kdx_scan_ext(struct task_struct *t, struct kdx_ext *ex)
{
	u64 actors = 0;
	u32 an = 0, k;
	char cn[48];

	memset(ex, 0, sizeof(*ex));
	if (!kdx_pl)
		return -ENOENT;
	if (kdx_u64(t, kdx_pl + LEVEL_AACTORS, &actors) || !kdx_ptr(actors))
		return -ENOENT;
	if (kdx_u32(t, kdx_pl + LEVEL_AACTORS_NUM, &an) || !an || an > KDX_MAX_ACTORS)
		return -ENOENT;

	for (k = 0; k < an; k++) {
		u64 a = 0, root = 0;
		float pos[3];
		int hk, lk;

		if (kdx_u64(t, actors + (u64)k * 8, &a) || !kdx_ptr(a))
			continue;
		if (kdx_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (kdx_is_player_pawn(cn))
			continue;
		hk = kdx_hazard_kind(cn);
		lk = hk >= 0 ? -1 : kdx_loot_kind(cn);
		if (hk < 0 && lk < 0)
			continue;
		if (kdx_u64(t, a + ACTOR_ROOT_COMPONENT, &root) || !kdx_ptr(root))
			continue;
		if (kdx_r(t, root + SCENECOMP_WORLD_TRANSL, pos, sizeof(pos)))
			continue;
		if (hk >= 0) {
			struct kdx_haz *h;

			if (ex->haz_count >= KDX_MAX_HAZ)
				continue;
			h = &ex->haz[ex->haz_count++];
			h->x = pos[0]; h->y = pos[1]; h->z = pos[2];
			h->kind = (u32)hk;
			strscpy(h->name, cn, sizeof(h->name));
		} else {
			struct kdx_loot *l;

			if (ex->loot_count >= KDX_MAX_LOOT)
				continue;
			l = &ex->loot[ex->loot_count++];
			l->x = pos[0]; l->y = pos[1]; l->z = pos[2];
			l->kind = (u32)lk;
			strscpy(l->name, cn, sizeof(l->name));
		}
	}
	return 0;
}

/* ------------------------- real skeleton extraction ---------------------- */

/*
 * Calibrated on PUBGM 1.39.13 (OPD2413, x64):
 *   ASTExtraPlayerCharacter + 0x658 -> USkeletalMeshComponent
 *   mesh + 0x1F0                   -> ComponentToWorld FTransform
 *   mesh + 0x848                   -> TArray<FTransform> bone array
 *   FTransform stride 0x30, Translation at +0x10
 * The kernel only copies floats (no FPU use); the client applies the
 * quaternion/translation/scale and projects each joint.
 */
static const u8 kdx_bone_map70[KDX_BONE_IDX_COUNT] = {
	1, 2, 3, 4, 5, 6, 8,            /* pelvis -> spine -> neck -> head */
	13, 14, 15, 16, 17,             /* arm A: clavicle -> shoulder -> elbow -> wrist -> finger */
	35, 36, 37, 38, 39,             /* arm B */
	58, 59, 60, 61,                 /* leg A: hip -> knee -> ankle -> toe */
	62, 63, 64, 65                  /* leg B */
};

/* 68-bone LOD/character layout: head at 7/8, arms 11..14/18 and 33..35/37/38,
 * legs 56..63. Normalised into the same 25 output slots. */
static const u8 kdx_bone_map68[KDX_BONE_IDX_COUNT] = {
	1, 2, 3, 4, 5, 6, 8,
	11, 12, 13, 14, 18,
	33, 34, 35, 37, 38,
	56, 57, 58, 59,
	60, 61, 62, 63
};

/* 65-bone layout: head 6/8, arms 11..15 and 32..36, legs 53..60. */
static const u8 kdx_bone_map65[KDX_BONE_IDX_COUNT] = {
	1, 2, 3, 4, 5, 6, 8,
	11, 12, 13, 14, 15,
	32, 33, 34, 35, 36,
	53, 54, 55, 56,
	57, 58, 59, 60
};

/* Alternate 70-bone layout (bone5 duplicates bone4, arms 7..11/35..39,
 * legs 56..63).  Head slots 5/6 are selected dynamically below. */
static const u8 kdx_bone_map70b[KDX_BONE_IDX_COUNT] = {
	1, 2, 3, 4, 6, 29, 31,
	7, 8, 9, 10, 11,
	35, 36, 37, 38, 39,
	56, 57, 58, 59,
	60, 61, 62, 63
};

static u32 kdx_positive_fbits(const u8 *buf, u32 stride, u32 idx)
{
	u32 v = 0;

	memcpy(&v, buf + idx * stride + MESH_BONE_TRANS + 8, 4);
	if (v & 0x80000000u)
		return 0;
	return v;
}

static void kdx_pick_top2(const u8 *buf, u32 stride, u32 cnt,
			  const u8 *cand, u32 n, u8 *head, u8 *top)
{
	u32 best = 0, second = 0;
	int bi = -1, si = -1;
	u32 i;

	for (i = 0; i < n; i++) {
		u32 idx = cand[i];
		u32 v;

		if (idx >= cnt)
			continue;
		v = kdx_positive_fbits(buf, stride, idx);
		if (v > best) {
			second = best;
			si = bi;
			best = v;
			bi = (int)idx;
		} else if (v > second) {
			second = v;
			si = (int)idx;
		}
	}
	if (bi < 0) {
		*head = 5;
		*top = 6;
		return;
	}
	*top = (u8)bi;
	*head = (si >= 0) ? (u8)si : (u8)bi;
}

/* --------------------- bone-name based layout mapping -------------------- */

#define KDX_SKEL_CACHE 24
struct kdx_skel_cache_ent {
	u64 skel;
	u64 info;
	u32 cnt;
	u32 valid;
	u8 map[KDX_BONE_IDX_COUNT];
};
static struct kdx_skel_cache_ent kdx_skel_cache[KDX_SKEL_CACHE];
static u32 kdx_skel_next;

static int kdx_build_name_map(struct task_struct *t, u64 info, u32 cnt, u8 *map)
{
	int pelvis = -1, spine = -1, spine1 = -1, spine2 = -1, neck = -1;
	int head = -1, headtop = -1;
	int clav[2] = {-1, -1}, upper[2] = {-1, -1}, fore[2] = {-1, -1};
	int hand[2] = {-1, -1}, finger[2] = {-1, -1};
	int thigh[2] = {-1, -1}, calf[2] = {-1, -1}, foot[2] = {-1, -1}, toe[2] = {-1, -1};
	u32 i, n = cnt < KDX_MAX_BONE_NAMES ? cnt : KDX_MAX_BONE_NAMES;

	for (i = 0; i < n; i++) {
		u32 fn = 0;
		char nm[KDX_BONE_NAME_LEN];
		bool twist;
		int side;

		if (kdx_r(t, info + (u64)i * 16, &fn, 4))
			continue;
		if (kdx_fname(t, fn, nm, sizeof(nm)))
			continue;

		if (kdx_icontains(nm, "Pelvis")) { if (pelvis < 0) pelvis = (int)i; continue; }
		if (kdx_icontains(nm, "Spine_03") || kdx_icontains(nm, "Spine3")) { spine2 = (int)i; continue; }
		if (kdx_icontains(nm, "Spine_02") || kdx_icontains(nm, "Spine2")) { spine1 = (int)i; continue; }
		if (kdx_icontains(nm, "Spine_01") || kdx_icontains(nm, "Spine1")) { spine = (int)i; continue; }
		if (kdx_icontains(nm, "Spine")) { if (spine < 0) spine = (int)i; continue; }
		if (kdx_icontains(nm, "Neck")) { if (neck < 0) neck = (int)i; continue; }
		if (kdx_icontains(nm, "HeadNub")) { headtop = (int)i; continue; }
		if (kdx_icontains(nm, "Head")) { if (head < 0) head = (int)i; continue; }

		twist = kdx_icontains(nm, "Twist") || kdx_icontains(nm, "Roll");
		if (twist)
			continue;
		{
			size_t nl = strlen(nm);
			char tail = nl ? nm[nl - 1] : 0;

			if (kdx_icontains(nm, "-L-") || kdx_icontains(nm, "Left") ||
			    kdx_icontains(nm, "_L_") || (nl >= 2 && nm[nl - 2] == '_' &&
			    (tail == 'l' || tail == 'L')))
				side = 0;
			else if (kdx_icontains(nm, "-R-") || kdx_icontains(nm, "Right") ||
				 kdx_icontains(nm, "_R_") || (nl >= 2 && nm[nl - 2] == '_' &&
				 (tail == 'r' || tail == 'R')))
				side = 1;
			else
				continue;
		}

		if (kdx_icontains(nm, "Clavicle")) { if (clav[side] < 0) clav[side] = (int)i; }
		else if (kdx_icontains(nm, "UpperArm")) { if (upper[side] < 0) upper[side] = (int)i; }
		else if (kdx_icontains(nm, "Forearm") || kdx_icontains(nm, "LowerArm")) { if (fore[side] < 0) fore[side] = (int)i; }
		else if (kdx_icontains(nm, "Hand")) { if (hand[side] < 0) hand[side] = (int)i; }
		else if (kdx_icontains(nm, "Finger") || kdx_icontains(nm, "Index") ||
			 kdx_icontains(nm, "Thumb")) { if (finger[side] < 0) finger[side] = (int)i; }
		else if (kdx_icontains(nm, "Thigh")) { if (thigh[side] < 0) thigh[side] = (int)i; }
		else if (kdx_icontains(nm, "Calf") || kdx_icontains(nm, "LowerLeg")) { if (calf[side] < 0) calf[side] = (int)i; }
		else if (kdx_icontains(nm, "Foot")) { if (foot[side] < 0) foot[side] = (int)i; }
		else if (kdx_icontains(nm, "Toe") || kdx_icontains(nm, "Ball")) { if (toe[side] < 0) toe[side] = (int)i; }
	}

	if (pelvis < 0 || spine < 0 || neck < 0 || head < 0)
		return -1;
	if (upper[0] < 0 && upper[1] < 0)
		return -1;
	if (thigh[0] < 0 && thigh[1] < 0)
		return -1;

	map[0] = (u8)pelvis;
	map[1] = (u8)spine;
	map[2] = (u8)(spine1 >= 0 ? spine1 : spine);
	map[3] = (u8)(spine2 >= 0 ? spine2 : (spine1 >= 0 ? spine1 : spine));
	map[4] = (u8)neck;
	map[5] = (u8)head;
	map[6] = (u8)(headtop >= 0 ? headtop : head);
	for (i = 0; i < 2; i++) {
		u32 b = 7 + i * 5;
		u32 l = 17 + i * 8;
		int c = clav[i] >= 0 ? clav[i] : (upper[i] >= 0 ? upper[i] : hand[i]);
		int u = upper[i] >= 0 ? upper[i] : (hand[i] >= 0 ? hand[i] : c);
		int f = fore[i] >= 0 ? fore[i] : (hand[i] >= 0 ? hand[i] : u);
		int h = hand[i] >= 0 ? hand[i] : f;
		int fg = finger[i] >= 0 ? finger[i] : h;
		int th = thigh[i] >= 0 ? thigh[i] : (thigh[i ^ 1] >= 0 ? thigh[i ^ 1] : pelvis);
		int ca = calf[i] >= 0 ? calf[i] : (calf[i ^ 1] >= 0 ? calf[i ^ 1] : th);
		int fo = foot[i] >= 0 ? foot[i] : (foot[i ^ 1] >= 0 ? foot[i ^ 1] : ca);
		int to = toe[i] >= 0 ? toe[i] : (toe[i ^ 1] >= 0 ? toe[i ^ 1] : fo);

		if (c < 0 || u < 0 || f < 0 || h < 0 || fg < 0)
			return -1;
		map[b + 0] = (u8)c;
		map[b + 1] = (u8)u;
		map[b + 2] = (u8)f;
		map[b + 3] = (u8)h;
		map[b + 4] = (u8)fg;
		map[l + 0] = (u8)th;
		map[l + 1] = (u8)ca;
		map[l + 2] = (u8)fo;
		map[l + 3] = (u8)to;
	}
	return 0;
}

static int kdx_scan_bones(struct task_struct *t, struct kdx_bone_frame *bf)
{
	u64 actors = 0;
	u32 an = 0, k;
	u32 stride = MESH_BONE_STRIDE;
	u8 *buf;
	char cn[48];

	memset(bf, 0, sizeof(*bf));
	if (!kdx_pl)
		return -ENOENT;
	if (stride < 0x20 || stride > 0x80)
		return -EINVAL;
	if (kdx_u64(t, kdx_pl + LEVEL_AACTORS, &actors) || !kdx_ptr(actors))
		return -ENOENT;
	if (kdx_u32(t, kdx_pl + LEVEL_AACTORS_NUM, &an) || !an || an > KDX_MAX_ACTORS)
		return -ENOENT;

	buf = kmalloc(4096, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (k = 0; k < an && bf->count < KDX_MAX_BONE_ENT; k++) {
		u64 a = 0, mesh = 0, q = 0;
		u32 cnt = 0, need, j;
		u8 map[KDX_BONE_IDX_COUNT];
		float tf[12];
		struct kdx_bone_ent *e;

		if (kdx_u64(t, actors + (u64)k * 8, &a) || !kdx_ptr(a))
			continue;
		if (kdx_class_name(t, a, cn, sizeof(cn)))
			continue;
		if (!kdx_is_player_pawn(cn))
			continue;
		if (kdx_u64(t, a + CHAR_MESH, &mesh) || !kdx_ptr(mesh))
			continue;
		if (kdx_r(t, mesh + MESH_COMPONENT_TO_WORLD, tf, sizeof(tf)))
			continue;
		if (kdx_u64(t, mesh + MESH_BONE_ARRAY, &q) || !kdx_ptr(q))
			continue;
		if (kdx_u32(t, mesh + MESH_BONE_ARRAY + 8, &cnt) || cnt < 20 || cnt > 256)
			continue;
		if (cnt < 40 || cnt > 80)
			continue;
		need = cnt * stride;
		if (need > 4096)
			continue;
		if (kdx_r(t, q, buf, need))
			continue;

		{
			static const u8 cand_head[] = { 5, 6, 7, 8, 11, 12 };
			static const u8 cand_head_b[] = { 28, 29, 30, 31, 32 };
			u8 head = 5, top = 6;
			bool mapped = false;
			u64 skel = 0, info = 0;
			u32 icnt = 0, ci;

			if (!kdx_u64(t, mesh + MESH_SKELETAL_MESH, &skel) && kdx_ptr(skel) &&
			    !kdx_u64(t, skel + SKELETAL_RAW_BONE_INFO, &info) && kdx_ptr(info) &&
			    !kdx_u32(t, skel + SKELETAL_RAW_BONE_INFO + 8, &icnt) && icnt == cnt) {
				for (ci = 0; ci < KDX_SKEL_CACHE; ci++) {
					struct kdx_skel_cache_ent *ce = &kdx_skel_cache[ci];

					if (ce->valid && ce->skel == skel && ce->info == info && ce->cnt == cnt) {
						memcpy(map, ce->map, sizeof(map));
						mapped = true;
						break;
					}
				}
				if (!mapped && kdx_build_name_map(t, info, cnt, map) == 0) {
					struct kdx_skel_cache_ent *ce = &kdx_skel_cache[kdx_skel_next++ % KDX_SKEL_CACHE];

					ce->skel = skel;
					ce->info = info;
					ce->cnt = cnt;
					ce->valid = 1;
					memcpy(ce->map, map, sizeof(map));
					mapped = true;
				}
			}
			if (mapped)
				goto bone_map_ready;

			if (cnt == 70 &&
			    memcmp(buf + 4 * stride + MESH_BONE_TRANS,
				   buf + 5 * stride + MESH_BONE_TRANS, 12) == 0) {
				memcpy(map, kdx_bone_map70b, sizeof(map));
				kdx_pick_top2(buf, stride, cnt, cand_head_b,
					      ARRAY_SIZE(cand_head_b), &head, &top);
			} else {
				if (cnt == 68)
					memcpy(map, kdx_bone_map68, sizeof(map));
				else if (cnt == 65)
					memcpy(map, kdx_bone_map65, sizeof(map));
				else
					memcpy(map, kdx_bone_map70, sizeof(map));
				kdx_pick_top2(buf, stride, cnt, cand_head,
					      ARRAY_SIZE(cand_head), &head, &top);
			}
			map[5] = head;
			map[6] = top;
		}
bone_map_ready:

		e = &bf->ent[bf->count];
		e->actor = a;
		e->count = KDX_BONE_IDX_COUNT;
		memcpy(e->quat, tf, 16);
		memcpy(e->trans, tf + 4, 12);
		memcpy(e->scale, tf + 8, 12);
		for (j = 0; j < KDX_BONE_IDX_COUNT; j++) {
			u32 idx = map[j];
			u32 off;

			if (idx >= cnt)
				continue;
			off = idx * stride + MESH_BONE_TRANS;
			if (off + 12 > need)
				continue;
			memcpy(e->bone[j], buf + off, 12);
		}
		bf->count++;
	}
	kfree(buf);
	return 0;
}

/* -------------------- autonomous target / device node -------------------- */

/*
 * Scan the task list for the game's main process and derive the load base of
 * libUE4.so from its executable, offset-zero VMA. Runs from ioctl context, so
 * no root helper process is needed. Called with kdx_lock held; throttled.
 */
static void kdx_autodetect_locked(void)
{
	struct task_struct *p, *cand = NULL;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	u32 pid = 0;
	u64 base = 0;

	if (time_before(jiffies, kdx_next_scan))
		return;
	kdx_next_scan = jiffies + HZ / 2;

	rcu_read_lock();
	for_each_process(p) {
		if (strncmp(p->comm, KDX_TARGET_COMM, strlen(KDX_TARGET_COMM)) == 0 ||
		    strncmp(p->comm, KDX_TARGET_COMM2, strlen(KDX_TARGET_COMM2)) == 0) {
			cand = p;
			get_task_struct(cand);
			break;
		}
	}
	rcu_read_unlock();

	if (cand) {
		pid = task_pid_nr(cand);
		mm = get_task_mm(cand);
		if (mm) {
			VMA_ITERATOR(vmi, mm, 0);

			mmap_read_lock(mm);
			for_each_vma(vmi, vma) {
				const char *name;

				if (!vma->vm_file || !(vma->vm_flags & VM_EXEC) ||
				    vma->vm_pgoff != 0)
					continue;
				name = vma->vm_file->f_path.dentry->d_name.name;
				if (name && strstr(name, "libUE4.so")) {
					base = (u64)vma->vm_start;
					break;
				}
			}
			mmap_read_unlock(mm);
			mmput(mm);
		}
		put_task_struct(cand);
	}

	if (base) {
		if (pid != kdx_pid || base != kdx_base) {
			kdx_ccache_clear();
			kdx_gnames = 0;
			kdx_world = kdx_pl = kdx_gs = 0;
			kdx_lteam = -1;
			kdx_pid = pid;
			kdx_base = base;
		}
	} else if (kdx_pid) {
		kdx_ccache_clear();
		kdx_gnames = 0;
		kdx_world = kdx_pl = kdx_gs = 0;
		kdx_lteam = -1;
		kdx_pid = 0;
		kdx_base = 0;
	}
}

/* --------------------------------- ioctl --------------------------------- */
static long kdx_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	long ret = 0;
	kuid_t caller = current_fsuid();

	/*
	 * The node is reachable through the generic ashmem device class, so
	 * enforce the authorised client UID here. Only the unprivileged client
	 * (UID 10349) and the root context are allowed to drive the interface.
	 */
	if (!uid_eq(caller, GLOBAL_ROOT_UID) &&
	    !uid_eq(caller, KUIDT_INIT(KDX_APP_UID)))
		return -EACCES;

	mutex_lock(&kdx_lock);
	kdx_autodetect_locked();
	mutex_unlock(&kdx_lock);

	switch (cmd) {
	case KDX_SET_TARGET: {
		struct kdx_target tg;
		struct task_struct *t;

		if (copy_from_user(&tg, u, sizeof(tg)))
			return -EFAULT;
		if (!tg.pid || !tg.base || (tg.base & 0xfff) || !kdx_ptr(tg.base))
			return -EINVAL;
		t = kdx_get_task(tg.pid);
		if (!t)
			return -ESRCH;
		mutex_lock(&kdx_lock);
		kdx_ccache_clear();
		kdx_pid = tg.pid;
		kdx_base = tg.base;
		kdx_gnames = 0;
		kdx_world = kdx_pl = kdx_gs = 0;
		kdx_lteam = -1;
		ret = kdx_u64(t, kdx_base + R_GNAMES, &kdx_gnames);
		if (!ret && !kdx_ptr(kdx_gnames))
			ret = -EIO;
		mutex_unlock(&kdx_lock);
		put_task_struct(t);
		return ret;
	}
	case KDX_SET_OFFSETS: {
		struct kdx_offsets o;

		if (copy_from_user(&o, u, sizeof(o)))
			return -EFAULT;
		if (!o.r_guobjects || !o.r_gnames ||
		    o.fname_block_shift < 8 || o.fname_block_shift > 20)
			return -EINVAL;
		mutex_lock(&kdx_lock);
		kdx_ofs = o;
		kdx_ccache_clear();
		kdx_gnames = 0;
		kdx_world = kdx_pl = kdx_gs = 0;
		kdx_lteam = -1;
		mutex_unlock(&kdx_lock);
		return 0;
	}
	case KDX_RESET:
		mutex_lock(&kdx_lock);
		kdx_pid = 0;
		kdx_base = 0;
		kdx_gnames = 0;
		kdx_world = kdx_pl = kdx_gs = 0;
		kdx_lteam = -1;
		kdx_ccache_clear();
		mutex_unlock(&kdx_lock);
		return 0;
	case KDX_DISCOVER: {
		struct kdx_world w;
		struct task_struct *t;

		memset(&w, 0, sizeof(w));
		mutex_lock(&kdx_lock);
		if (!kdx_pid) {
			w.status = -ENOENT;
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				w.status = -ESRCH;
				ret = -ESRCH;
			} else {
				ret = kdx_discover(t, kdx_base, &w);
				put_task_struct(t);
				if (ret && !w.status)
					w.status = ret;
			}
		}
		mutex_unlock(&kdx_lock);
		if (copy_to_user(u, &w, sizeof(w)) && !ret)
			ret = -EFAULT;
		return ret;
	}
	case KDX_POLL: {
		struct kdx_frame *fr;
		struct task_struct *t;

		fr = kzalloc(sizeof(*fr), GFP_KERNEL);
		if (!fr)
			return -ENOMEM;
		mutex_lock(&kdx_lock);
		if (!kdx_pid || !kdx_world) {
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = kdx_fill_frame(t, fr);
				put_task_struct(t);
			}
		}
		mutex_unlock(&kdx_lock);
		if (!ret && copy_to_user(u, fr, sizeof(*fr)))
			ret = -EFAULT;
		kfree(fr);
		return ret;
	}
	case KDX_SCAN_EXT: {
		struct kdx_ext *ex;
		struct task_struct *t;

		ex = kzalloc(sizeof(*ex), GFP_KERNEL);
		if (!ex)
			return -ENOMEM;
		mutex_lock(&kdx_lock);
		if (!kdx_pid || !kdx_world) {
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = kdx_scan_ext(t, ex);
				put_task_struct(t);
			}
		}
		mutex_unlock(&kdx_lock);
		if (!ret && copy_to_user(u, ex, sizeof(*ex)))
			ret = -EFAULT;
		kfree(ex);
		return ret;
	}
	case KDX_READ: {
		struct kdx_read_req *rq;
		struct task_struct *t;

		rq = kmalloc(sizeof(*rq), GFP_KERNEL);
		if (!rq)
			return -ENOMEM;
		if (copy_from_user(rq, u, sizeof(*rq))) {
			kfree(rq);
			return -EFAULT;
		}
		if (rq->len == 0 || rq->len > KDX_READ_MAX) {
			kfree(rq);
			return -EINVAL;
		}
		mutex_lock(&kdx_lock);
		if (!kdx_pid || !kdx_base) {
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = kdx_r(t, rq->addr, rq->data, rq->len);
				put_task_struct(t);
			}
		}
		rq->status = (__s32)ret;
		mutex_unlock(&kdx_lock);
		if (copy_to_user(u, rq, sizeof(*rq)))
			ret = -EFAULT;
		kfree(rq);
		return ret;
	}
	case KDX_POLL_BONES: {
		struct kdx_bone_frame *bf;
		struct task_struct *t;

		bf = kzalloc(sizeof(*bf), GFP_KERNEL);
		if (!bf)
			return -ENOMEM;
		mutex_lock(&kdx_lock);
		if (!kdx_pid || !kdx_world) {
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = kdx_scan_bones(t, bf);
				put_task_struct(t);
			}
		}
		mutex_unlock(&kdx_lock);
		if (!ret && copy_to_user(u, bf, sizeof(*bf)))
			ret = -EFAULT;
		kfree(bf);
		return ret;
	}
	case KDX_BONE_NAMES: {
		struct kdx_bone_names_req *rq;
		struct task_struct *t;
		u64 mesh = 0, skel = 0, info = 0;
		u32 icnt = 0, i;

		rq = kzalloc(sizeof(*rq), GFP_KERNEL);
		if (!rq)
			return -ENOMEM;
		if (copy_from_user(rq, u, sizeof(*rq))) {
			kfree(rq);
			return -EFAULT;
		}
		mutex_lock(&kdx_lock);
		if (!kdx_pid || !rq->actor) {
			ret = -ENOENT;
		} else {
			t = kdx_get_task(kdx_pid);
			if (!t) {
				ret = -ESRCH;
			} else {
				ret = kdx_u64(t, rq->actor + CHAR_MESH, &mesh);
				if (!ret && (!kdx_ptr(mesh) ||
					     kdx_u64(t, mesh + MESH_SKELETAL_MESH, &skel) ||
					     !kdx_ptr(skel) ||
					     kdx_u64(t, skel + SKELETAL_RAW_BONE_INFO, &info) ||
					     !kdx_ptr(info) ||
					     kdx_u32(t, skel + SKELETAL_RAW_BONE_INFO + 8, &icnt)))
					ret = -ENOENT;
				if (!ret) {
					if (icnt > KDX_MAX_BONE_NAMES)
						icnt = KDX_MAX_BONE_NAMES;
					rq->count = icnt;
					for (i = 0; i < icnt; i++) {
						u32 fn = 0;

						if (kdx_r(t, info + (u64)i * 16, &fn, 4))
							continue;
						kdx_fname(t, fn, rq->name[i], KDX_BONE_NAME_LEN);
					}
				}
				put_task_struct(t);
			}
		}
		rq->status = (__s32)ret;
		mutex_unlock(&kdx_lock);
		if (copy_to_user(u, rq, sizeof(*rq)))
			ret = -EFAULT;
		kfree(rq);
		return ret;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations kdx_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = kdx_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = kdx_ioctl,
#endif
};

static unsigned int kdx_major;

static int __init kdx_init(void)
{
	int ret = register_chrdev(0, KDX_DEV_NAME, &kdx_fops);

	if (ret < 0)
		return ret;
	kdx_major = (unsigned int)ret;

	kdx_class = class_create(KDX_CLASS_NAME);
	if (IS_ERR(kdx_class)) {
		ret = PTR_ERR(kdx_class);
		kdx_class = NULL;
		unregister_chrdev(kdx_major, KDX_DEV_NAME);
		return ret;
	}
	kdx_device = device_create(kdx_class, NULL, MKDEV(kdx_major, 0), NULL, KDX_NODE_NAME);
	if (IS_ERR(kdx_device)) {
		ret = PTR_ERR(kdx_device);
		kdx_device = NULL;
		class_destroy(kdx_class);
		kdx_class = NULL;
		unregister_chrdev(kdx_major, KDX_DEV_NAME);
		return ret;
	}
	return 0;
}

static void __exit kdx_exit(void)
{
	if (kdx_device)
		device_destroy(kdx_class, MKDEV(kdx_major, 0));
	if (kdx_class)
		class_destroy(kdx_class);
	unregister_chrdev(kdx_major, KDX_DEV_NAME);
}

late_initcall(kdx_init);
module_exit(kdx_exit);

MODULE_LICENSE("GPL");
