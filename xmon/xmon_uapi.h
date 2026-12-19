/* SPDX-License-Identifier: GPL-2.0 */
/* xmon_uapi.h - shared user/kernel ABI for the PUBGM 1.39.13 UE4 kernel cheat */
#ifndef XMON_UAPI_H
#define XMON_UAPI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define XM_MAX_ENT      128
#define XM_NAME_LEN     48

#define XM_FLAG_AI      0x01u
#define XM_FLAG_DEAD    0x02u
#define XM_FLAG_LOCAL   0x04u

struct xm_ent {
    __u64 actor;
    __u32 player_key;
    __s32 team;
    float x, y, z;          /* actor origin (capsule center), cm */
    float hp;
    __u32 flags;
    char  name[XM_NAME_LEN];/* UTF-8, NUL terminated */
    __u32 pad;
};

struct xm_cam {
    float loc[3];
    float rot[3];           /* pitch, yaw, roll (degrees) */
    float fov;              /* horizontal FOV degrees */
    float aspect;
    __u32 valid;
    __u32 pad;
};

struct xm_frame {
    struct xm_cam cam;
    __u32 count;
    __u32 pad;
    struct xm_ent ent[XM_MAX_ENT];
};

struct xm_target {
    __u32 pid;
    __u32 pad;
    __u64 base;             /* libUE4.so mapping base */
};

struct xm_world {
    __u64 world;
    __u64 persistent_level;
    __u64 gamestate;
    __u64 controller;
    __u64 local_pawn;
    __s32 local_team;
    __s32 status;           /* 0 = ok, negative errno on failure */
    __u32 num_actors;
    __u32 pad;
};

struct xm_touch {
    __s32 x, y;
    __s32 down;             /* 0=release, 1=down, 2=move, 3=tap */
};

#define XM_IOC_MAGIC    0x9d
#define XM_SET_TARGET   _IOW(XM_IOC_MAGIC, 1, struct xm_target)
#define XM_DISCOVER     _IOR(XM_IOC_MAGIC, 2, struct xm_world)
#define XM_POLL         _IOR(XM_IOC_MAGIC, 3, struct xm_frame)
#define XM_TOUCH        _IOW(XM_IOC_MAGIC, 4, struct xm_touch)
#define XM_RESET        _IO(XM_IOC_MAGIC, 5)

#endif /* XMON_UAPI_H */
