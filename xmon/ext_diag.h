/* SPDX-License-Identifier: GPL-2.0 */
#ifndef EXT_DIAG_UAPI_H
#define EXT_DIAG_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define EXT_MAX_ENT      128
#define EXT_NAME_LEN     48

#define EXT_FLAG_AI      0x01u
#define EXT_FLAG_DEAD    0x02u
#define EXT_FLAG_LOCAL   0x04u

struct ext_ent {
    __u64 actor;
    __u32 player_key;
    __s32 team;
    float x, y, z;
    float hp;
    __u32 flags;
    char  name[EXT_NAME_LEN];
    __u32 pad;
};

struct ext_cam {
    float loc[3];
    float rot[3];
    float fov;
    float aspect;
    __u32 valid;
    __u32 pad;
};

struct ext_frame {
    struct ext_cam cam;
    __u32 count;
    __u32 pad;
    struct ext_ent ent[EXT_MAX_ENT];
};

struct ext_target {
    __u32 pid;
    __u32 pad;
    __u64 base;
};

struct ext_world {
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

struct ext_offsets {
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
};

#define EXT_IOC_MAGIC    0x9d
#define EXT_SET_TARGET   _IOW(EXT_IOC_MAGIC, 1, struct ext_target)
#define EXT_DISCOVER     _IOR(EXT_IOC_MAGIC, 2, struct ext_world)
#define EXT_POLL         _IOR(EXT_IOC_MAGIC, 3, struct ext_frame)
#define EXT_SET_OFFSETS  _IOW(EXT_IOC_MAGIC, 6, struct ext_offsets)
#define EXT_RESET        _IO(EXT_IOC_MAGIC, 5)

#endif /* EXT_DIAG_UAPI_H */
