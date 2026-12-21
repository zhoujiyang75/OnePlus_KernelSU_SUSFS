/* SPDX-License-Identifier: GPL-2.0 */
#ifndef KDX_DIAG_UAPI_H
#define KDX_DIAG_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define KDX_MAX_ENT      128
#define KDX_NAME_LEN     48
#define KDX_MAX_HAZ      24
#define KDX_MAX_LOOT     64
#define KDX_EXT_NAME_LEN 32
#define KDX_BONE_IDX_COUNT 25
#define KDX_MAX_BONE_ENT 32

#define KDX_FLAG_AI      0x01u
#define KDX_FLAG_DEAD    0x02u
#define KDX_FLAG_LOCAL   0x04u

struct kdx_ent {
    __u64 actor;
    __u32 player_key;
    __s32 team;
    float x, y, z;
    float hp;
    __u32 flags;
    char  name[KDX_NAME_LEN];
    __u32 pad;
};

struct kdx_cam {
    float loc[3];
    float rot[3];
    float fov;
    float aspect;
    __u32 valid;
    __u32 pad;
};

struct kdx_frame {
    struct kdx_cam cam;
    __u32 count;
    __u32 pad;
    struct kdx_ent ent[KDX_MAX_ENT];
};

struct kdx_target {
    __u32 pid;
    __u32 pad;
    __u64 base;
};

struct kdx_world {
    __u64 world;
    __u64 persistent_level;
    __u64 gamestate;
    __u64 controller;
    __u64 local_pawn;
    __s32 local_team;
    __s32 status;
    __u32 num_actors;
    __u32 pad;
};

struct kdx_offsets {
    __u32 r_guobjects;
    __u32 r_gnames;
    __u32 fuobject_items;
    __u32 fuobject_num;
    __u32 uobj_class_private;
    __u32 uobj_fname_index;
    __u32 fname_block_shift;
    __u32 fname_entry_string;
    __u32 world_persistent_level;
    __u32 world_gamestate;
    __u32 level_aactors;
    __u32 level_aactors_num;
    __u32 actor_root_component;
    __u32 scenecomp_world_transl;
    __u32 pc_acknowledged_pawn;
    __u32 pc_camera_manager;
    __u32 pcm_pov_loc;
    __u32 pcm_pov_rot;
    __u32 pcm_pov_fov;
    __u32 pcm_pov_aspect;
    __u32 char_playername;
    __u32 char_playerkey;
    __u32 char_teamid;
    __u32 char_bisai;
    __u32 char_health;
    __u32 char_bdead;
    __u32 char_mesh;
    __u32 mesh_bone_array;
    __u32 mesh_bone_stride;
    __u32 mesh_bone_trans;
    __u32 mesh_component_to_world;
    __u32 mesh_skeletal_mesh;
    __u32 skeletal_raw_bone_info;
};

/* Additional world objects collected by KDX_SCAN_EXT.  Coordinates are UE4
 * world centimetres; the client projects them with the camera from KDX_POLL. */
struct kdx_haz {
    float x, y, z;
    __u32 kind;                 /* 0 frag, 1 smoke, 2 fire, 3 flash, 4 other */
    char name[KDX_EXT_NAME_LEN];
};

struct kdx_loot {
    float x, y, z;
    __u32 kind;                 /* 0 generic, 1 weapon, 2 ammo, 3 armour, 4 medical, 5 throwable */
    char name[KDX_EXT_NAME_LEN];
};

struct kdx_ext {
    __u32 haz_count;
    __u32 loot_count;
    struct kdx_haz haz[KDX_MAX_HAZ];
    struct kdx_loot loot[KDX_MAX_LOOT];
};

/* Calibration-only readback used by the local bone-offset probe. */
#define KDX_READ_MAX 4096
struct kdx_read_req {
    __u64 addr;
    __u32 len;
    __s32 status;
    __u8 data[KDX_READ_MAX];
};

#define KDX_MAX_BONE_NAMES 80
#define KDX_BONE_NAME_LEN  48
struct kdx_bone_names_req {
    __u64 actor;
    __u32 count;
    __s32 status;
    char name[KDX_MAX_BONE_NAMES][KDX_BONE_NAME_LEN];
};

/* Selected component-space skeleton joints for each live player pawn. */
struct kdx_bone_ent {
    __u64 actor;
    __u32 count;
    __u32 pad;
    float quat[4];
    float trans[3];
    float scale[3];
    float pad2;
    float bone[KDX_BONE_IDX_COUNT][3];
};

struct kdx_bone_frame {
    __u32 count;
    __u32 pad;
    struct kdx_bone_ent ent[KDX_MAX_BONE_ENT];
};

#define KDX_IOC_MAGIC    0x9d
#define KDX_SET_TARGET   _IOW(KDX_IOC_MAGIC, 1, struct kdx_target)
#define KDX_DISCOVER     _IOR(KDX_IOC_MAGIC, 2, struct kdx_world)
#define KDX_POLL         _IOR(KDX_IOC_MAGIC, 3, struct kdx_frame)
#define KDX_SET_OFFSETS  _IOW(KDX_IOC_MAGIC, 6, struct kdx_offsets)
#define KDX_RESET        _IO(KDX_IOC_MAGIC, 5)
#define KDX_SCAN_EXT     _IOR(KDX_IOC_MAGIC, 7, struct kdx_ext)
#define KDX_READ         _IOWR(KDX_IOC_MAGIC, 8, struct kdx_read_req)
#define KDX_POLL_BONES   _IOR(KDX_IOC_MAGIC, 9, struct kdx_bone_frame)
#define KDX_BONE_NAMES   _IOWR(KDX_IOC_MAGIC, 10, struct kdx_bone_names_req)

#endif /* KDX_DIAG_UAPI_H */
