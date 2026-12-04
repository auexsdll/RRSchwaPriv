/* rr_draw.c - Render ROB RUN snapshots with the gpu.cpp drawing interface.
 *
 * The frame includes player labels, boxes, radar, world markers, vehicle hulls
 * and a skinned reference body. Full-rig poses are filtered in world space
 * before projection. When a rig is unavailable, estimated body points keep
 * basic markers visible. rr_game.c supplies snapshots; this module draws them.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#include "gpu.h"
#include "menu_bridge.h"
#include "rr_game.h"
#include "rr_draw.h"
#include "rr_cham_model.h"
#include "rr_body_joints.h"
#include "rr_vehicle_cham_model.h"
#include "rr_models.h"

static RGBA slot_color(int i) {
    BR_Config* b = br_get();
    if (i < 0 || i >= BR_COLOR_COUNT) return RRGB(255, 255, 255);
    const unsigned char* c = b->color[i].rgb;
    return RARGB(255, c[0], c[1], c[2]);
}

/* Map replicated role names to marker colors for cops, robbers and civilians. */
static RGBA role_color(const char* role) {
    if (strstr(role, "cop")) return RRGB(90, 170, 255);
    if (strstr(role, "robber")) return RRGB(255, 86, 86);
    if (strstr(role, "hubber") || strstr(role, "civilian")) return RRGB(220, 220, 220);
    if (strstr(role, "citizen")) return RRGB(200, 230, 200);
    return 0;
}

static RGBA player_color(const RR_PLAYER* p) {
    if (p->relationships & RR_REL_CLAN) return RRGB(218, 153, 255);
    if (p->relationships & RR_REL_POLICE) return RRGB(86, 255, 246);
    if (p->dead) return slot_color(5);
    RGBA color = role_color(p->role);
    return color ? color : slot_color(0);
}

static void corner_box(float x, float y, float w, float h, RGBA col, float stroke) {
    float cx = w * 0.28f;
    float cy = h * 0.28f;
    if (cx < 3) cx = 3;
    if (cy < 3) cy = 3;
    float l = x, t = y, r = x + w, b = y + h;
    gpu_pen(col, stroke);
    r_line(l, t, l + cx, t);
    r_line(l, t, l, t + cy);
    r_line(r, t, r - cx, t);
    r_line(r, t, r, t + cy);
    r_line(l, b, l + cx, b);
    r_line(l, b, l, b - cy);
    r_line(r, b, r - cx, b);
    r_line(r, b, r, b - cy);
}

typedef struct {
    uint64_t object, rig;
    int32_t id;
    uint32_t sampled_at;
    uint32_t last_used;
    int crouch, dead, inveh, full_rig;
    RR_V3 root;
    RR_V3 diag_delta, diag_bone;
    int diag_have_delta, diag_have_bone;
    RR_V3 diag_shape[3], diag_shape_older[3];
    int diag_shape_count;
    RR_V3 anchors[RR_MAX_BONES + 2]; /* feet, head, then skeleton points */
    float skin[RR_CHAM_BONES][12];
} CHAM_VISUAL_POSE;
static int g_cham_diag_enabled;
static RR_CHAM_DIAG g_cham_diag;
void cham_diag_enable(void) { memset(&g_cham_diag,0,sizeof(g_cham_diag)); g_cham_diag_enabled=1; }
RR_CHAM_DIAG cham_diag_results(void) { return g_cham_diag; }

static const CHAM_VISUAL_POSE* cham_visual_pose(const RR_PLAYER* p) {
    static CHAM_VISUAL_POSE poses[RR_MAX_PLAYERS];
    static uint32_t serial;
    ++serial;
    CHAM_VISUAL_POSE* previous = &poses[0];
    for (int i = 0; i < RR_MAX_PLAYERS; ++i) {
        CHAM_VISUAL_POSE* candidate = &poses[i];
        if (candidate->object == p->addr && candidate->id == p->id && candidate->rig == p->cham_rig) {
            previous = candidate;
            break;
        }
        if (serial - candidate->last_used > serial - previous->last_used) previous = candidate;
    }
    previous->last_used = serial;
    int same = previous->object == p->addr && previous->id == p->id && previous->rig == p->cham_rig &&
               previous->crouch == p->crouch && previous->dead == p->dead && previous->inveh == p->inveh &&
               previous->full_rig == p->full_rig;
    uint32_t elapsed = p->cham_sample_at - previous->sampled_at;
    const float* first_bone = p->cham_skin[0];
    /* A skin matrix includes the inverse bind transform. Its translation
       moves as the torso rotates, even when the character root is stationary. */
    RR_V3 root = p->mesh_bones ? p->pos :
        (RR_V3){first_bone[3], first_bone[7], first_bone[11]};
    float dx = root.x - previous->root.x;
    float dy = root.y - previous->root.y;
    float dz = root.z - previous->root.z;
    if (same && elapsed == 0) {
        /* The rig sample did not change but the entity may still have moved
           (the game samples poses less often than positions). Carry the old
           pose with the new root, otherwise the box stays behind and then
           jumps forward when the next sample arrives. */
        if (g_cham_diag_enabled) ++g_cham_diag.repeated;
        if (dx*dx + dy*dy + dz*dz > 1.0e-6f && dx*dx + dy*dy + dz*dz <= 0.64f) {
            for (int bone = 0; bone < RR_CHAM_BONES; ++bone) {
                float* smoothed = previous->skin[bone];
                smoothed[3] += dx;
                smoothed[7] += dy;
                smoothed[11] += dz;
            }
            previous->anchors[0].x += dx;
            previous->anchors[0].y += dy;
            previous->anchors[0].z += dz;
            previous->anchors[1].x += dx;
            previous->anchors[1].y += dy;
            previous->anchors[1].z += dz;
            if (p->full_rig) {
                /* Skeleton markers come from the skin, which just moved. */
                for (int bone = 0; bone < RR_CHAM_BONES; ++bone) {
                    const float* m = previous->skin[bone];
                    const float* a = rr_cham_bones[bone].anchor;
                    previous->anchors[bone + 2] = (RR_V3){
                        m[0]*a[0]+m[1]*a[1]+m[2]*a[2]+m[3],
                        m[4]*a[0]+m[5]*a[1]+m[6]*a[2]+m[7],
                        m[8]*a[0]+m[9]*a[1]+m[10]*a[2]+m[11]};
                }
            }
            previous->root = root;
        }
        return previous;
    }
    int reset = !same || elapsed >= 100 || dx*dx + dy*dy + dz*dz > 0.64f;
    if (g_cham_diag_enabled) {
        ++g_cham_diag.fresh;
        int identity = previous->object == p->addr && previous->id == p->id && previous->rig == p->cham_rig;
        if (!identity) ++g_cham_diag.initial;
        else {
            if (!same) ++g_cham_diag.state;
            if (elapsed >= 100) ++g_cham_diag.gap;
            if (dx*dx+dy*dy+dz*dz > 0.64f) ++g_cham_diag.jump;
            if (elapsed > g_cham_diag.max_gap_ms) g_cham_diag.max_gap_ms=elapsed;
            float jump=sqrtf(dx*dx+dy*dy+dz*dz);
            if (jump > g_cham_diag.max_jump_m) g_cham_diag.max_jump_m=jump;
            RR_V3 bone={p->cham_skin[RR_RIG_M_HEAD_1_JNT][3]-root.x,p->cham_skin[RR_RIG_M_HEAD_1_JNT][7]-root.y,p->cham_skin[RR_RIG_M_HEAD_1_JNT][11]-root.z};
            if (same && elapsed>0 && elapsed<100) {
                if (jump>.01f) {
                    ++g_cham_diag.moving_samples;
                    float prev_len=sqrtf(previous->diag_delta.x*previous->diag_delta.x + previous->diag_delta.y*previous->diag_delta.y + previous->diag_delta.z*previous->diag_delta.z);
                    float dot=dx*previous->diag_delta.x+dy*previous->diag_delta.y+dz*previous->diag_delta.z;
                    if (previous->diag_have_delta && prev_len>.01f && dot<-.5f*jump*prev_len) ++g_cham_diag.reversals;
                }
                if (previous->diag_have_bone) {
                    float bx=bone.x-previous->diag_bone.x, by=bone.y-previous->diag_bone.y, bz=bone.z-previous->diag_bone.z;
                    float delta=sqrtf(bx*bx+by*by+bz*bz);
                    if (delta>.15f) ++g_cham_diag.bone_jumps;
                    if (delta>g_cham_diag.max_bone_delta_m) g_cham_diag.max_bone_delta_m=delta;
                }
                const int indices[3]={RR_RIG_M_HEAD_1_JNT,RR_RIG_L_ARM_2_JNT,RR_RIG_R_ARM_2_JNT};
                for (int q=0;q<3;++q) {
                    const float* mat=p->cham_skin[indices[q]];
                    RR_V3 now_shape={mat[3]-root.x,mat[7]-root.y,mat[11]-root.z};
                    RR_V3 last=previous->diag_shape[q], older=previous->diag_shape_older[q];
                    float dx1=now_shape.x-last.x,dy1=now_shape.y-last.y,dz1=now_shape.z-last.z;
                    float dx2=now_shape.x-older.x,dy2=now_shape.y-older.y,dz2=now_shape.z-older.z;
                    if (previous->diag_shape_count>=2 && dx1*dx1+dy1*dy1+dz1*dz1>.0225f && dx2*dx2+dy2*dy2+dz2*dz2<.0064f) {
                        if (q==0) ++g_cham_diag.head_spikes;
                        else if (q==1) ++g_cham_diag.left_spikes;
                        else ++g_cham_diag.right_spikes;
                    }
                    previous->diag_shape_older[q]=last;
                    previous->diag_shape[q]=now_shape;
                }
                if (previous->diag_shape_count<2) ++previous->diag_shape_count;
            } else {
                previous->diag_shape_count=0;
            }
            previous->diag_delta=(RR_V3){dx,dy,dz}; previous->diag_have_delta=same && elapsed>0 && elapsed<100;
            previous->diag_bone=bone; previous->diag_have_bone=1;
        }
        if (!identity) { previous->diag_have_delta=0; previous->diag_have_bone=0; previous->diag_shape_count=0; }
    }
    /* Keep the filtered rig close to the current pose while damping small
     * animation jitter. A long filter makes moving targets visibly trail. */
    float blend = (float)elapsed / ((float)elapsed + 3.0f);
    if (reset) {
        memcpy(previous->skin, p->cham_skin, sizeof(previous->skin));
    } else {
        /* Carry the entire pose with the live root immediately. Filter only
         * the remaining bone motion so the body stays with the runner. */
        for (int bone = 0; bone < RR_CHAM_BONES; ++bone) {
            float* smoothed = previous->skin[bone];
            const float* live = p->cham_skin[bone];
            if(!isfinite(live[0]) || !isfinite(smoothed[0])) {
                memcpy(smoothed,live,sizeof(previous->skin[bone]));continue;
            }
            /* Keep the root and torso responsive; damp arm/hand jitter and
             * damp the legs separately while seated in a moving vehicle. */
            float bone_blend=blend;
            if (bone>=RR_RIG_L_ARM_0_JNT && bone<=RR_RIG_R_ARMTWIST_JNT)
                bone_blend=(float)elapsed/((float)elapsed+20.0f);
            else if (p->inveh && bone>=RR_RIG_L_LEG_1_JNT && bone<=RR_RIG_R_FOOT_2_JNT)
                bone_blend=(float)elapsed/((float)elapsed+14.0f);
            smoothed[3] += dx;
            smoothed[7] += dy;
            smoothed[11] += dz;
            for (int component = 0; component < 12; ++component)
                smoothed[component] += (live[component] - smoothed[component]) * bone_blend;
        }
    }
    /* Project markers from the same filtered world pose as the mesh. Keep
       camera motion immediate by applying this before screen projection. */
    for (int i = 0; i < RR_MAX_BONES + 2; ++i) {
        if (p->full_rig && i>=2) {
            int bone=i-2;
            if(!isfinite(p->bone[bone][0]) || !isfinite(p->bone[bone][1]) || !isfinite(p->bone[bone][2])) {
                previous->anchors[i]=(RR_V3){NAN,NAN,NAN};continue;
            }
            const float* m=previous->skin[bone];
            const float* a=rr_cham_bones[bone].anchor;
            previous->anchors[i]=(RR_V3){
                m[0]*a[0]+m[1]*a[1]+m[2]*a[2]+m[3],
                m[4]*a[0]+m[5]*a[1]+m[6]*a[2]+m[7],
                m[8]*a[0]+m[9]*a[1]+m[10]*a[2]+m[11]};
            continue;
        }
        RR_V3 live;
        if (i == 0) live = p->pos;
        else if (i == 1) live = p->head;
        else memcpy(&live, p->bone[i - 2], sizeof(live));
        RR_V3* anchor = &previous->anchors[i];
        if (reset) *anchor = live;
        else {
            anchor->x += dx + (live.x - anchor->x - dx) * blend;
            anchor->y += dy + (live.y - anchor->y - dy) * blend;
            anchor->z += dz + (live.z - anchor->z - dz) * blend;
        }
    }
    previous->object = p->addr;
    previous->id = p->id;
    previous->rig = p->cham_rig;
    previous->sampled_at = p->cham_sample_at;
    previous->crouch = p->crouch;
    previous->dead = p->dead;
    previous->inveh = p->inveh;
    previous->full_rig = p->full_rig;
    previous->root = root;
    return previous;
}
void cham_diag_sample(const RR_PLAYER* player) {
    if (player && player->valid && !player->local && !player->is_vehicle && !player->is_loot &&
        player->cham_valid && player->cham_rig && player->cham_sample_at) (void)cham_visual_pose(player);
}

/* Render the offline shared game mesh, skinned to this character's live rig.
 * Clothing and body variations may differ from this shared reference mesh. */
static int mesh_highlight(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh, RGBA color) {
    if (!p->cham_valid) return 0;
    const float (*skin)[12] = p->cham_skin;
    if (p->cham_rig && p->cham_sample_at) skin = cham_visual_pose(p)->skin;
    float points[RR_CHAM_VERTICES*2];
    RR_V3 positions[RR_CHAM_VERTICES];
    for (int i=0;i<RR_CHAM_VERTICES;++i) {
        const RR_CHAM_VERTEX* v=&rr_cham_vertices[i]; RR_V3 world={0,0,0}; float total=0;
        for (int k=0;k<4;++k) {
            float w=v->weight[k]; int bone=v->bone[k];
            if (w<=0.0001f || bone>=RR_CHAM_BONES) continue;
            const float* m=skin[bone];
            world.x+=w*(m[0]*v->p[0]+m[1]*v->p[1]+m[2]*v->p[2]+m[3]);
            world.y+=w*(m[4]*v->p[0]+m[5]*v->p[1]+m[6]*v->p[2]+m[7]);
            world.z+=w*(m[8]*v->p[0]+m[9]*v->p[1]+m[10]*v->p[2]+m[11]);
            total+=w;
        }
        positions[i].x=positions[i].y=positions[i].z=NAN;
        if (total<0.9f || total>1.1f || !isfinite(world.x) || !isfinite(world.y) || !isfinite(world.z)) continue;
        float dx=world.x-p->pos.x,dy=world.y-p->pos.y,dz=world.z-p->pos.z;
        if (dx*dx+dy*dy+dz*dz>36.0f) continue;
        positions[i]=world;
    }
    game_w2s_many(cam,positions,RR_CHAM_VERTICES,vw,vh,points);
    return r_fill_triangles(points,RR_CHAM_VERTICES,rr_cham_triangles,RR_CHAM_TRIANGLES,
                            (color&0x00FFFFFFu)|0x66000000u)>0;
}

/* A silhouette only a few pixels tall cannot show readable detail. Skipping it
 * avoids uploading thousands of triangles for characters at the far edge of a
 * very large draw distance. */
static int cham_too_small(const RR_PLAYER* p, const RR_CAMERA* cam, int vh) {
    if (!(p->dist > 0.0f) || vh < 16 || !cam || !(cam->fov > 1.0f)) return 0;
    float tan_half = tanf(cam->fov * 3.14159265f / 360.0f);
    if (!(tan_half > 0.01f)) return 0;
    float px = (float)vh * 1.7f / (2.0f * p->dist * tan_half);
    return px < 4.0f;
}

/* Draw anatomical parent links. Attachment helpers can be parked at the
 * character origin and must not appear as body skeleton segments. */
static void draw_full_skeleton(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    RR_V3 world[RR_CHAM_BONES]; float xy[RR_CHAM_BONES*2];
    memcpy(world,p->bone,sizeof(world));
    game_w2s_many(cam,world,RR_CHAM_BONES,vw,vh,xy);
    for (int b=0;b<RR_CHAM_BONES;++b) {
        int parent=rr_cham_bones[b].parent;
        if (parent<0 || parent>=RR_CHAM_BONES) continue;
        if(!rr_rig_is_skeleton_joint(b) || !rr_rig_is_skeleton_joint(parent))continue;
        float x=xy[b*2],y=xy[b*2+1],px=xy[parent*2],py=xy[parent*2+1];
        if (isfinite(x) && isfinite(y) && isfinite(px) && isfinite(py)) r_line(px,py,x,y);
    }
}

/* Build short labels without variadic formatting in the draw loop. */
static void fmt_num(char* out, size_t n, unsigned v, const char* suffix) {
    char tmp[16];
    int k = 0;
    size_t o = 0;
    if (!n) return;
    do { tmp[k++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && k < 15);
    while (k > 0 && o + 1 < n) out[o++] = tmp[--k];
    while (suffix && *suffix && o + 1 < n) out[o++] = *suffix++;
    out[o] = 0;
}
static void fmt_copy(char* out, size_t n, const char* a, const char* b) {
    size_t o = 0;
    if (!n) return;
    if (a) while (*a && o + 1 < n) out[o++] = *a++;
    if (b) while (*b && o + 1 < n) out[o++] = *b++;
    out[o] = 0;
}

static int world_marker_visible(const RR_PLAYER* p, const BR_Config* b) {
    return ((p->is_loot == 1 && b->show_loot) || (p->is_loot == 2 && b->show_loot_nodes))
               ? br_loot_rarity_visible(b, p->loot_rarity)
               : (p->is_loot == 3 && b->show_containers) ||
           (p->is_loot == 4 && b->show_doors) ||
           (p->is_loot == 5 && b->show_dropped_loot) ||
           (p->is_loot == 6 && b->show_vehicle_loot) ||
           (p->is_loot == 7 && b->show_houses);
}

/* Keep every ESP layer inside the actual camera viewport. game_w2s allows
 * a small off-screen margin for projection, so check pixel bounds as well. */
static int point_on_screen(const RR_CAMERA* cam, const RR_V3* pos, int vw, int vh) {
    float x, y;
    if (!game_w2s(cam, pos, vw, vh, &x, &y)) return 0;
    /* Use a margin: a body whose centre is just outside the frame can still
     * have its box or head dot on screen, and dropping it looked like the ESP
     * randomly failed to show nearby targets. */
    float mx = (float)vw * 0.08f, my = (float)vh * 0.08f;
    return x >= -mx && x <= (float)vw + mx && y >= -my && y <= (float)vh + my;
}

static int player_on_screen(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    return point_on_screen(cam, &p->pos, vw, vh) ||
           (!p->is_loot && !p->is_vehicle && point_on_screen(cam, &p->head, vw, vh));
}

static void draw_radar(const RR_PLAYER* arr, int n, const RR_CAMERA* cam,
                       int vw, int vh, const BR_Config* b) {
    const RR_PLAYER* local = NULL;
    for (int i = 0; i < n; ++i) {
        if (arr[i].valid && arr[i].local == RR_LOCAL_CONFIRMED) {
            local = &arr[i];
            break;
        }
    }
    /* Match the centre of ROB RUN's top-left minimap at 1920x1080; scale the
     * HUD coordinates with height so the overlay follows the game client. */
    float width = fminf((float)vh * (210.0f / 1080.0f), (float)vw * .25f);
    float height = fminf((float)vh * (180.0f / 1080.0f), (float)vw * .25f);
    if (!local || width < 70.0f || height < 70.0f || b->radar_range <= 0) return;
    float fx = cam->fwd.x, fz = cam->fwd.z;
    float length = hypotf(fx, fz);
    if (!(length > 0.01f) || !isfinite(length)) {
        fx = sinf(local->rot_yaw);
        fz = cosf(local->rot_yaw);
    } else {
        fx /= length;
        fz /= length;
    }
    float cx = (float)vh * (148.0f / 1080.0f);
    float cy = (float)vh * (130.0f / 1080.0f);
    float left = cx - width * .5f, top = cy - height * .5f;
    float plot_x = width * .5f - 6.0f, plot_y = height * .5f - 6.0f;
    float range = (float)b->radar_range;
    /* The transparent centre leaves the game's map and icons visible. */
    r_rect(left, top, width, height, RARGB(180, 230, 224, 245), 1.0f);

    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || p->local) continue;
        if (!player_on_screen(p, cam, vw, vh)) continue;
        if (p->is_vehicle && (!b->radar_world || !b->show_vehicle_markers)) continue;
        if (p->is_loot) {
            if (!b->radar_world || !world_marker_visible(p, b)) continue;
        } else if (!p->is_vehicle && !rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        float dx = p->pos.x - local->pos.x, dz = p->pos.z - local->pos.z;
        float lateral=dx*fz-dz*fx, forward=dx*fx+dz*fz;
        if (!(fabsf(lateral)<=range && fabsf(forward)<=range)) continue;
        float x = cx + lateral*(plot_x/range), y = cy - forward*(plot_y/range);
        if (p->is_vehicle) {
            r_fill_ellipse(x, y, 2.8f, 2.8f, RRGB(255, 214, 110));
            continue;
        }
        if (p->is_loot) {
            RGBA color = p->is_loot == 1 ? RRGB(235, 235, 235) :
                         p->is_loot == 2 ? RRGB(201, 155, 255) :
                         p->is_loot == 3 ? RRGB(255, 190, 92) :
                         p->is_loot == 4 ? RRGB(200, 200, 200) :
                         p->is_loot == 5 ? RRGB(111, 232, 145) :
                         p->is_loot == 7 ? RRGB(255, 196, 120) : RRGB(105, 178, 255);
            r_fill_ellipse(x, y, 2.3f, 2.3f, color);
            continue;
        }
        RGBA color = player_color(p);
        if (p->dead) r_ellipse(x, y, 3.0f, 3.0f, color, 1.0f);
        else {
            r_fill_ellipse(x, y, 4.5f, 4.5f, RRGB(16, 11, 25));
            r_fill_ellipse(x, y, 3.1f, 3.1f, color);
        }
    }
}

static const RR_VEHICLE_MESH* vehicle_mesh_name(const char* name) {
    char key[RR_NAME_MAX];
    size_t length = 0;
    for (const unsigned char* c = (const unsigned char*)name; *c && length < sizeof(key) - 1; ++c) {
        if (isalnum(*c)) key[length++] = (char)tolower(*c);
    }
    key[length] = '\0';
    for (size_t i = 0; i < sizeof(rr_vehicle_meshes) / sizeof(rr_vehicle_meshes[0]); ++i) {
        const RR_VEHICLE_MESH* mesh = &rr_vehicle_meshes[i];
        if (strstr(key, mesh->name)) return mesh;
        /* Game names can omit a leading zero in the variant number: the
         * prefab fukurouspark08 is reported as fukurou_spark_8. */
        const char* digits = mesh->name;
        while (*digits && !isdigit((unsigned char)*digits)) ++digits;
        if (*digits == '0' && isdigit((unsigned char)digits[1])) {
            char alias[RR_NAME_MAX];
            size_t prefix = (size_t)(digits - mesh->name);
            snprintf(alias, sizeof(alias), "%.*s%s", (int)prefix, mesh->name, digits + 1);
            if (strstr(key, alias)) return mesh;
        }
    }
    return NULL;
}

static const RR_VEHICLE_MESH* vehicle_mesh(const RR_PLAYER* p) {
    return vehicle_mesh_name(p->name);
}

static int vehicle_icon(const char* name, float x, float y, float width, float height) {
    static const short* const hulls[] = {
        vehicle_hull_0_positions, vehicle_hull_1_positions, vehicle_hull_2_positions,
        vehicle_hull_3_positions, vehicle_hull_4_positions, vehicle_hull_5_positions,
        vehicle_hull_6_positions, vehicle_hull_7_positions, vehicle_hull_8_positions,
        vehicle_hull_9_positions, vehicle_hull_10_positions, vehicle_hull_11_positions,
        vehicle_hull_12_positions, vehicle_hull_13_positions
    };
    const RR_VEHICLE_MESH* mesh = vehicle_mesh_name(name);
    if (!mesh) return 0;
    for (int i = 0; i < (int)(sizeof(hulls) / sizeof(hulls[0])); ++i)
        if (mesh->positions == hulls[i]) return r_vehicle_icon(i, x, y, width, height);
    return 0;
}

static void draw_vehicle_cham(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    if (!point_on_screen(cam, &p->pos, vw, vh)) return;
    const RR_VEHICLE_MESH* mesh = vehicle_mesh(p);
    if (!mesh) return;
    RR_V3 positions[RR_VEHICLE_MESH_MAX_VERTICES];
    float projected[2 * RR_VEHICLE_MESH_MAX_VERTICES];
    const float* pose = p->vehicle_pose;
    for (int i = 0; i < mesh->vertices; ++i) {
        const short* v = mesh->positions + 3 * i;
        float x = v[0] * 0.001f, y = v[1] * 0.001f, z = v[2] * 0.001f;
        positions[i] = (RR_V3){
            pose[0] * x + pose[1] * y + pose[2] * z + pose[3],
            pose[4] * x + pose[5] * y + pose[6] * z + pose[7],
            pose[8] * x + pose[9] * y + pose[10] * z + pose[11]
        };
    }
    game_w2s_many(cam, positions, mesh->vertices, vw, vh, projected);
    float left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (int i = 0; i < mesh->vertices; ++i) {
        float x = projected[2 * i], y = projected[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) continue;
        left = fminf(left, x); right = fmaxf(right, x);
        top = fminf(top, y); bottom = fmaxf(bottom, y);
    }
    if (right < 0 || bottom < 0 || left > vw || top > vh || right - left < 2.0f || bottom - top < 2.0f) return;
    /* A single translucent amber identifies the vehicle independently of the
     * role colors used for its occupants. */
    RGBA color = RARGB(80, 255, 181, 65);
    r_fill_triangles(projected, mesh->vertices, mesh->triangles, mesh->faces, color);
}

/* ---- local model layer --------------------------------------------------
 * Draws a model the user picked (bundled pack, game hull or a dropped-in .obj)
 * in place of our own vehicle. This is our renderer only: the game keeps its
 * own art and no data leaves this machine, so nobody else can see it. */
static RR_V3 g_model_world[RR_MODEL_MAX_VERTICES];
static float g_model_screen[2 * RR_MODEL_MAX_VERTICES];

static void draw_model_at(const RR_MODEL* model, const float* pose, const RR_CAMERA* cam,
                          int vw, int vh, RGBA color, float scale, int yaw_deg, int lift_cm) {
    if (!model || !pose || !model->mesh.vertices) return;
    float radians = (float)yaw_deg * 3.14159265f / 180.0f;
    float cs = cosf(radians), sn = sinf(radians);
    int count = model->mesh.vertices;
    if (count > RR_MODEL_MAX_VERTICES) count = RR_MODEL_MAX_VERTICES;
    for (int i = 0; i < count; ++i) {
        const short* v = model->mesh.positions + 3 * i;
        float x = v[0] * 0.001f * scale, y = v[1] * 0.001f * scale, z = v[2] * 0.001f * scale;
        float rx = x * cs + z * sn, rz = -x * sn + z * cs;
        g_model_world[i] = (RR_V3){
            pose[0] * rx + pose[1] * y + pose[2] * rz + pose[3],
            pose[4] * rx + pose[5] * y + pose[6] * rz + pose[7] + (float)lift_cm * 0.01f,
            pose[8] * rx + pose[9] * y + pose[10] * rz + pose[11]
        };
    }
    game_w2s_many(cam, g_model_world, count, vw, vh, g_model_screen);
    float left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (int i = 0; i < count; ++i) {
        float x = g_model_screen[2 * i], y = g_model_screen[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) continue;
        left = fminf(left, x); right = fmaxf(right, x);
        top = fminf(top, y); bottom = fmaxf(bottom, y);
    }
    if (right < 0 || bottom < 0 || left > vw || top > vh ||
        right - left < 2.0f || bottom - top < 2.0f) return;
    r_fill_triangles(g_model_screen, count, model->mesh.triangles, model->mesh.faces, color);
}

/* ---- skinned characters (CJ-style) --------------------------------------
 * A low-poly humanoid drawn as fat capsules between the character's live bone
 * matrices (RR_PLAYER.cham_skin, the palette the body hulls already use). The
 * capsules follow walking, aiming and crouching because the matrices come from
 * the game rig every frame. This is our renderer only: nobody else sees the
 * character, and the game's own art, hitboxes and physics stay untouched.
 */
enum { CH_SHIRT, CH_PANTS, CH_SKIN, CH_DARK, CH_GROUPS };

typedef struct { float r, gr, b; } CH_RGB3;
typedef struct { CH_RGB3 g[CH_GROUPS]; float build; } CH_PALETTE;

static const CH_PALETTE g_char_palette[3] = {
    { { { 238, 238, 232 }, { 58, 78, 132 }, { 198, 150, 112 }, { 44, 42, 40 } }, 1.18f },  /* CJ      */
    { { {  96, 112,  74 }, { 70, 74,  60 }, { 190, 144, 108 }, { 38, 40, 36 } }, 1.05f },  /* soldier */
    { { { 122, 128, 138 }, { 36, 38,  44 }, { 200, 152, 116 }, { 30, 30, 34 } }, 1.00f }   /* civilian */
};

typedef struct { short a, b; float ra, rb; unsigned char group; } CH_SEG;
#define CH_HEAD_TOP 0.24f   /* head cap height above the head joint, metres */

static const CH_SEG g_char_segments[] = {
    { RR_RIG_M_SPINE_1_JNT, RR_RIG_M_SPINE_2_JNT,  0.155f, 0.165f, CH_PANTS },
    { RR_RIG_M_SPINE_2_JNT, RR_RIG_M_SPINE_3_JNT,  0.175f, 0.185f, CH_SHIRT },
    { RR_RIG_M_SPINE_3_JNT, RR_RIG_M_NECK_JNT,     0.185f, 0.075f, CH_SHIRT },
    { RR_RIG_M_NECK_JNT,    RR_RIG_M_HEAD_1_JNT,   0.055f, 0.055f, CH_SKIN  },
    { RR_RIG_M_HEAD_1_JNT,  -1,                    0.125f, 0.115f, CH_SKIN  },
    { RR_RIG_L_ARM_0_JNT, RR_RIG_L_ARM_1_JNT, 0.062f, 0.050f, CH_SHIRT },
    { RR_RIG_L_ARM_1_JNT, RR_RIG_L_ARM_2_JNT, 0.050f, 0.040f, CH_SHIRT },
    { RR_RIG_L_ARM_2_JNT, RR_RIG_L_ARM_3_JNT, 0.040f, 0.045f, CH_SKIN  },
    { RR_RIG_R_ARM_0_JNT, RR_RIG_R_ARM_1_JNT, 0.062f, 0.050f, CH_SHIRT },
    { RR_RIG_R_ARM_1_JNT, RR_RIG_R_ARM_2_JNT, 0.050f, 0.040f, CH_SHIRT },
    { RR_RIG_R_ARM_2_JNT, RR_RIG_R_ARM_3_JNT, 0.040f, 0.045f, CH_SKIN  },
    { RR_RIG_L_LEG_1_JNT, RR_RIG_L_LEG_2_JNT,  0.095f, 0.085f, CH_PANTS },
    { RR_RIG_L_LEG_2_JNT, RR_RIG_L_LEG_3_JNT,  0.085f, 0.065f, CH_PANTS },
    { RR_RIG_L_LEG_3_JNT, RR_RIG_L_FOOT_1_JNT, 0.065f, 0.055f, CH_DARK  },
    { RR_RIG_R_LEG_1_JNT, RR_RIG_R_LEG_2_JNT,  0.095f, 0.085f, CH_PANTS },
    { RR_RIG_R_LEG_2_JNT, RR_RIG_R_LEG_3_JNT,  0.085f, 0.065f, CH_PANTS },
    { RR_RIG_R_LEG_3_JNT, RR_RIG_R_FOOT_1_JNT, 0.065f, 0.055f, CH_DARK  }
};

static RR_V3 g_char_world[8];
static float g_char_screen[16];
#define CH_POINTS_CAP 160   /* 8 points x 2 floats x up to 10 segments per group */
#define CH_INDEX_CAP  240   /* 10 triangles x 3 indices x up to 8 segments       */
static float g_char_points[CH_GROUPS][CH_POINTS_CAP];
static unsigned short g_char_index[CH_GROUPS][CH_INDEX_CAP];

/* Rigid stand-in palette: bind-pose anchors rotated by the character yaw, used
 * only until the live rig samples for this character. */
static void char_rigid_skin(float (*skin)[12], float yaw_deg, const RR_V3* feet) {
    float radians = yaw_deg * 3.14159265f / 180.0f;
    float cs = cosf(radians), sn = sinf(radians);
    for (int b = 0; b < RR_CHAM_BONES; ++b) {
        const float* a = rr_cham_bones[b].anchor;
        float* m = skin[b];
        m[0] = cs;  m[1] = 0.0f; m[2] = -sn; m[3] = feet->x + cs * a[0] - sn * a[2];
        m[4] = 0.0f; m[5] = 1.0f; m[6] = 0.0f; m[7] = feet->y + a[1];
        m[8] = sn;  m[9] = 0.0f; m[10] = cs; m[11] = feet->z + sn * a[0] + cs * a[2];
    }
}

static void draw_character_body(const RR_PLAYER* p, const float (*skin)[12], const CH_PALETTE* pal,
                                const RR_CAMERA* cam, int vw, int vh, int alpha, float scale,
                                int lift_cm) {
    int made[CH_GROUPS] = { 0, 0, 0, 0 };
    int tris[CH_GROUPS] = { 0, 0, 0, 0 };
    float lift = (float)lift_cm * 0.01f;
    for (size_t s = 0; s < sizeof(g_char_segments) / sizeof(g_char_segments[0]); ++s) {
        const CH_SEG* seg = &g_char_segments[s];
        const float* ma = skin[seg->a];
        RR_V3 ja = { ma[3], ma[7] + lift, ma[11] };
        RR_V3 jb;
        if (seg->b >= 0) { const float* mb = skin[seg->b]; jb = (RR_V3){ mb[3], mb[7] + lift, mb[11] }; }
        else jb = (RR_V3){ ja.x, ja.y + CH_HEAD_TOP, ja.z };
        if (!isfinite(ja.x) || !isfinite(ja.y) || !isfinite(ja.z) ||
            !isfinite(jb.x) || !isfinite(jb.y) || !isfinite(jb.z)) continue;
        float dx = jb.x - ja.x, dy = jb.y - ja.y, dz = jb.z - ja.z;
        float length = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!(length > 0.01f)) continue;
        dx /= length; dy /= length; dz /= length;
        /* Square cross-section around the segment axis. */
        float ux = dz, uy = 0.0f, uz = -dx;               /* axis x world-up */
        float ul = sqrtf(ux * ux + uz * uz);
        if (ul < 1e-4f) { ux = 1.0f; uy = 0.0f; uz = 0.0f; }
        else { ux /= ul; uz /= ul; }
        float vx = dy * uz - dz * uy, vy = dz * ux - dx * uz, vz = dx * uy - dy * ux;
        float ra = seg->ra * pal->build * scale, rb = seg->rb * pal->build * scale;
        float sx[4] = { -1.0f, 1.0f, 1.0f, -1.0f }, sy[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
        for (int c = 0; c < 4; ++c) {
            g_char_world[c] = (RR_V3){ ja.x + (ux * sx[c] + vx * sy[c]) * ra,
                                       ja.y + (uy * sx[c] + vy * sy[c]) * ra,
                                       ja.z + (uz * sx[c] + vz * sy[c]) * ra };
            g_char_world[4 + c] = (RR_V3){ jb.x + (ux * sx[c] + vx * sy[c]) * rb,
                                           jb.y + (uy * sx[c] + vy * sy[c]) * rb,
                                           jb.z + (uz * sx[c] + vz * sy[c]) * rb };
        }
        game_w2s_many(cam, g_char_world, 8, vw, vh, g_char_screen);
        int group = seg->group;
        int base = made[group];
        if (base + 8 > CH_POINTS_CAP / 2 || tris[group] + 10 > CH_INDEX_CAP / 3) continue;
        memcpy(&g_char_points[group][2 * base], g_char_screen, sizeof g_char_screen);
        unsigned short* idx = &g_char_index[group][tris[group] * 3];
        for (int q = 0; q < 4; ++q) {                      /* four side quads */
            int n0 = base + q, n1 = base + ((q + 1) & 3);
            idx[0] = (unsigned short)n0; idx[1] = (unsigned short)n1; idx[2] = (unsigned short)(n1 + 4);
            idx[3] = (unsigned short)n0; idx[4] = (unsigned short)(n1 + 4); idx[5] = (unsigned short)(n0 + 4);
            idx += 6;
        }
        idx[0] = (unsigned short)(base + 4); idx[1] = (unsigned short)(base + 5);
        idx[2] = (unsigned short)(base + 6); idx[3] = (unsigned short)(base + 4);
        idx[4] = (unsigned short)(base + 6); idx[5] = (unsigned short)(base + 7);
        tris[group] += 10;
        made[group] += 8;
    }
    for (int g = 0; g < CH_GROUPS; ++g) {
        if (!tris[g]) continue;
        const CH_RGB3* rgb = &pal->g[g];
        r_fill_triangles(g_char_points[g], made[g], g_char_index[g], tris[g],
                         RARGB(alpha, (unsigned char)rgb->r, (unsigned char)rgb->gr, (unsigned char)rgb->b));
    }
}

static void draw_character_layer(const RR_PLAYER* arr, int n, const RR_MODEL* model,
                                 const BR_Config* b, const RR_CAMERA* cam, int vw, int vh) {
    const CH_PALETTE* pal = &g_char_palette[model->variant % 3];
    float scale = (float)b->models_scale / 100.0f;
    int every = b->models_target == 1;
    static float rigid[RR_CHAM_BONES][12];
    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || p->is_vehicle || p->is_loot) continue;
        if (!every && !p->local) continue;
        if (every && !p->local && b->max_distance > 0 &&
            p->dist > (float)b->max_distance / 100.0f) continue;
        const float (*skin)[12] = p->cham_skin;
        int live = p->cham_valid;
        if (live && p->cham_rig && p->cham_sample_at) skin = cham_visual_pose(p)->skin;
        if (!live) {
            /* No sampled rig for this character: stand the body up from its
             * bind pose so the model still appears where it belongs. */
            char_rigid_skin(rigid, p->rot_yaw, &p->pos);
            skin = rigid;
        }
        draw_character_body(p, skin, pal, cam, vw, vh, b->models_alpha, scale, b->models_lift);
    }
}

/* Vehicle pose without the cham cache: the hull only needs the translation and
 * the heading, both of which every vehicle entry carries anyway. */
static void vehicle_pose_of(const RR_PLAYER* p, float pose[12]) {
    if (p->vehicle_cham_valid) {
        memcpy(pose, p->vehicle_pose, sizeof pose[0] * 12);
        return;
    }
    float radians = p->rot_yaw * 3.14159265f / 180.0f;
    float cs = cosf(radians), sn = sinf(radians);
    pose[0] = cs;  pose[1] = 0.0f; pose[2] = -sn; pose[3] = p->pos.x;
    pose[4] = 0.0f; pose[5] = 1.0f; pose[6] = 0.0f; pose[7] = p->pos.y;
    pose[8] = sn;  pose[9] = 0.0f; pose[10] = cs; pose[11] = p->pos.z;
}

static void draw_model_layer(const RR_PLAYER* arr, int n, const BR_Config* b,
                             const RR_CAMERA* cam, int vw, int vh) {
    if (!b->models_on || b->models_id <= 0 || n <= 0) return;
    const RR_MODEL* model = rr_models_get(b->models_id);
    if (!model) return;
    RGBA color = RARGB(b->models_alpha, 126, 214, 255);
    float scale = (float)b->models_scale / 100.0f;

    if (model->source == RR_MODEL_SRC_CHAR) {
        draw_character_layer(arr, n, model, b, cam, vw, vh);
        return;
    }

    if (b->models_target == 1) {           /* every vehicle on the map */
        float pose[12];
        for (int i = 0; i < n; ++i) {
            const RR_PLAYER* p = &arr[i];
            if (!p->valid || !p->is_vehicle) continue;
            if (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f) continue;
            vehicle_pose_of(p, pose);
            draw_model_at(model, pose, cam, vw, vh, color, scale,
                          b->models_yaw, b->models_lift);
        }
        return;
    }

    const RR_PLAYER* self = NULL;
    for (int i = 0; i < n; ++i)
        if (arr[i].valid && arr[i].local == RR_LOCAL_CONFIRMED) { self = &arr[i]; break; }
    if (!self)
        for (int i = 0; i < n; ++i) if (arr[i].valid && arr[i].local) { self = &arr[i]; break; }
    if (!self) return;

    /* Vehicle hulls sit on our own car while we are seated; without a vehicle
     * the same model parks under the character instead of vanishing. */
    if (self->vehicle_id >= 0) {
        float pose[12];
        for (int i = 0; i < n; ++i) {
            const RR_PLAYER* p = &arr[i];
            if (!p->valid || !p->is_vehicle) continue;
            if (p->id != self->vehicle_id) continue;
            vehicle_pose_of(p, pose);
            draw_model_at(model, pose, cam, vw, vh, color, scale,
                          b->models_yaw, b->models_lift);
            return;
        }
    }
    {
        float radians = self->rot_yaw * 3.14159265f / 180.0f;
        float cs = cosf(radians), sn = sinf(radians);
        float pose[12] = {
            cs, 0.0f, -sn, self->pos.x,
            0.0f, 1.0f, 0.0f, self->pos.y,
            sn, 0.0f, cs, self->pos.z
        };
        draw_model_at(model, pose, cam, vw, vh, color, scale, b->models_yaw, b->models_lift);
    }
}

static void draw_loot(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    static const char* const rarity_names[] = { "", "Common", "Uncommon", "Rare", "Epic", "Legendary", "Exotic" };
    static const RGBA rarity_colors[] = {
        RRGB(230, 230, 230), RRGB(230, 230, 230), RRGB(111, 232, 145), RRGB(105, 178, 255),
        RRGB(211, 155, 255), RRGB(255, 190, 92), RRGB(255, 113, 149)
    };
    float x, y;
    if (!game_w2s(cam, &p->pos, vw, vh, &x, &y) ||
        x < 0.0f || x > (float)vw || y < 0.0f || y > (float)vh) return;

    /* Sadece baktigimiz / crosshair civarindaki objeleri filtrele (ekran kalabaligini engelle) */
    float cx = (float)vw * 0.5f, cy = (float)vh * 0.5f;
    float dist_from_crosshair = sqrtf((x - cx)*(x - cx) + (y - cy)*(y - cy));

    /* Kapi ve dunya nesneleri icin crosshair odaklama: eger bakmiyorsak ve uzaktaysa cizme.
     * Evler buyuk oldugu icin bu filtre onlara uygulanmaz. */
    if (p->is_loot >= 3 && p->is_loot != 7) {
        if (dist_from_crosshair > 160.0f && p->dist > 30.0f) return;
    }

    int rarity = p->loot_rarity >= 1 && p->loot_rarity <= 6 ? p->loot_rarity : 0;
    const char* name = p->name[0] ? p->name : "Loot";
    const char* prefix = p->is_loot == 2 ? "Node: " : "";
    char label[RR_NAME_MAX + 80];
    if (p->is_loot == 7) {
        snprintf(label, sizeof(label), "House: %s%s%s (%.0f m)", name,
                 p->plot_under_construction ? " / building" : "",
                 p->plot_locked ? " / locked" : " / open", p->dist);
    } else {
        snprintf(label, sizeof(label), "%s%s%s%s (%.0f m)", prefix, name,
                 rarity ? " / " : "", rarity_names[rarity], p->dist);
    }
    RGBA color = rarity_colors[rarity];
    if (p->is_loot == 2) r_ellipse(x, y, 4.0f, 4.0f, color, 1.5f);
    else r_fill_ellipse(x, y, 4.0f, 4.0f, color);
    gpu_font(12.0f);
    r_text(x, y + 6.0f, label, color, RT_CENTER | RT_OUTLINE);
}

static const RR_PLAYER* focused_property(const RR_PLAYER* arr, int n,
                                         const RR_CAMERA* cam, int vw, int vh) {
    const RR_PLAYER* focused = NULL;
    const float cx = vw * 0.5f, cy = vh * 0.5f;
    float best_distance_sq = 180.0f * 180.0f;
    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* marker = &arr[i];
        /* The snapshot supplies property anchors as door markers and, when the
         * plot scan resolves, house markers. */
        if (!marker->valid || (marker->is_loot != 4 && marker->is_loot != 7) ||
            !(marker->dist < 100.0f)) continue;
        float sx, sy;
        if (!game_w2s(cam, &marker->pos, vw, vh, &sx, &sy)) continue;
        float dx = sx - cx, dy = sy - cy;
        float distance_sq = dx * dx + dy * dy;
        if (distance_sq < best_distance_sq) {
            best_distance_sq = distance_sq;
            focused = marker;
        }
    }
    return focused;
}

static void draw_property_card(const RR_PLAYER* marker, int vw, const BR_Config* config) {
    const float width = fminf(396.0f, vw - 24.0f);
    if (width < 260.0f) return;
    const float x = (vw - width) * 0.5f, y = 65.0f;
    const float cell_width = (width - 32.0f) * 0.5f;
    const RGBA panel = RARGB(246, 16, 23, 34);
    const RGBA cell = RRGB(27, 38, 52);
    const RGBA text = RRGB(239, 246, 251);
    const RGBA muted = RRGB(165, 185, 203);
    const RGBA mint = RRGB(112, 235, 185);

    r_fill_round(x, y + 4.0f, width, 117.0f, 12.0f, RARGB(90, 0, 0, 0));
    r_fill_round(x, y, width, 117.0f, 12.0f, RRGB(54, 79, 97));
    r_fill_round(x + 1.0f, y + 1.0f, width - 2.0f, 115.0f, 11.0f, panel);

    if (!r_brand_logo(x + 10.0f, y - 11.0f, 76.0f)) {
        gpu_font(10.0f);
        r_text(x + 48.0f, y + 21.0f, "SCHWAPRIV", mint, RT_CENTER);
    }
    gpu_font(16.0f);
    r_text(x + 94.0f, y + 11.0f, "Target property", text, RT_LEFT);
    gpu_font(11.0f);
    const char* name = marker->name;
    if (strncmp(name, "Door: ", 6) == 0) name += 6;
    char distance[24];
    snprintf(distance, sizeof(distance), "%.0f m", marker->dist);
    float distance_x = x + width - 14.0f;
    float name_width = width - 120.0f - r_text_width(distance);
    if (!name[0] || r_text_width(name) > name_width) name = marker->plot_known ? "House" : "Door marker";
    r_text(x + 94.0f, y + 34.0f, name, muted, RT_LEFT);
    r_text(distance_x, y + 34.0f, distance, mint, RT_RIGHT);

    if (marker->plot_known) {
        char status[64];
        snprintf(status, sizeof(status), "%s%s",
                 marker->plot_locked ? "Locked to owner" : "Open slot",
                 marker->plot_under_construction ? " / under construction" : "");
        gpu_font(10.0f);
        r_text(x + 94.0f, y + 47.0f, status, muted, RT_LEFT);
    }

    const float money_x = x + 12.0f, alarm_x = money_x + cell_width + 8.0f;
    const float row_y = y + 60.0f;
    r_fill_round(money_x, row_y, cell_width, 45.0f, 8.0f, cell);
    r_fill_round(alarm_x, row_y, cell_width, 45.0f, 8.0f, cell);

    if (config->show_house_money) r_hud_icon("cash_1", money_x + 7.0f, row_y + 6.0f, 26.0f, 33.0f);
    r_ellipse(alarm_x + 20.0f, row_y + 22.5f, 9.0f, 9.0f, muted, 1.2f);
    gpu_font(12.0f);
    r_text(alarm_x + 20.0f, row_y + 14.0f, "?", muted, RT_CENTER);

    gpu_font(10.0f);
    r_text(money_x + 37.0f, row_y + 6.0f, "Nearby cash", muted, RT_LEFT);
    r_text(alarm_x + 37.0f, row_y + 6.0f, "Nearby panel", muted, RT_LEFT);
    gpu_font(12.0f);
    char cash[40];
    if (marker->nearby_cash_known) snprintf(cash, sizeof cash, "$%d", marker->nearby_cash);
    r_text(money_x + 37.0f, row_y + 20.0f,
           !config->show_house_money ? "Hidden" : marker->nearby_cash_known ? cash : "Not observed", text, RT_LEFT);
    r_text(alarm_x + 37.0f, row_y + 20.0f,
           !config->show_house_security ? "Hidden" : marker->nearby_panel_known
           ? (marker->nearby_panel_hacked ? "Hacked" : "Present") : "Not observed", text, RT_LEFT);
}

/* The reader publishes a snapshot and the overlay paints it a few frames
 * later. Drawing that stale position over a live game frame makes moving
 * targets slide behind their real body. Keep the previous published position
 * per entity and lead it along the measured velocity by the snapshot age. */
typedef struct {
    uint64_t addr;
    int32_t id;
    RR_V3 pos, head;
    DWORD at;
} RR_DRAW_VEL;
static RR_DRAW_VEL g_draw_vel[RR_MAX_PLAYERS];

static void draw_lead(const RR_PLAYER* p, float age_ms, RR_V3* out_delta) {
    *out_delta = (RR_V3){0, 0, 0};
    if (!p->addr || p->is_loot || p->is_vehicle || age_ms <= 0.0f) return;
    DWORD now = timeGetTime();
    RR_DRAW_VEL* slot = NULL, *oldest = &g_draw_vel[0];
    for (int i = 0; i < RR_MAX_PLAYERS; ++i) {
        RR_DRAW_VEL* c = &g_draw_vel[i];
        if (c->addr == p->addr && c->id == p->id) { slot = c; break; }
        if ((DWORD)(now - c->at) > (DWORD)(now - oldest->at)) oldest = c;
    }
    if (!slot) slot = oldest;   /* reuse the least recently seen slot */
    DWORD elapsed = slot->at ? now - slot->at : 0;
    if (slot->addr == p->addr && slot->id == p->id &&
        elapsed >= 8 && elapsed <= 150) {
        float seconds = (float)elapsed * 0.001f;
        float vx = (p->pos.x - slot->pos.x) / seconds;
        float vy = (p->pos.y - slot->pos.y) / seconds;
        float vz = (p->pos.z - slot->pos.z) / seconds;
        float speed = sqrtf(vx*vx + vy*vy + vz*vz);
        /* Only trust plausible character motion; a teleport or a scene
         * change must not be extrapolated. */
        if (speed >= 0.3f && speed <= 60.0f) {
            float lead = age_ms * 0.001f;
            if (lead > 0.09f) lead = 0.09f;
            *out_delta = (RR_V3){vx * lead, vy * lead, vz * lead};
        }
    }
    slot->addr = p->addr;
    slot->id = p->id;
    slot->pos = p->pos;
    slot->head = p->head;
    slot->at = now;
}

/* CPU-skinned chams cost a full vertex pass per character. Draw the nearest
 * ones first and cap the total; a crowd of twenty skinned meshes already
 * exceeds the frame budget of the game the overlay runs beside. */
#define RR_CHAM_BUDGET 20
/* Ascending-distance selection with a fixed budget. out[] holds indices. */
static int nearest_cham_players(const RR_PLAYER* arr, int n, const BR_Config* b,
                                const RR_CAMERA* cam, int vw, int vh, int* out, int cap) {
    int count = 0;
    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || (p->local && !b->show_self) || p->is_loot || p->is_vehicle) continue;
        if (!b->cham_on || !p->cham_valid) continue;
        if (!(p->dist >= 0.0f)) continue;
        if (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f) continue;
        if (!rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        if (!player_on_screen(p, cam, vw, vh)) continue;
        if (cham_too_small(p, cam, vh)) continue;
        if (count == cap && p->dist >= arr[out[cap - 1]].dist) continue;
        int at = count < cap ? count : cap - 1;
        while (at > 0 && arr[out[at - 1]].dist > p->dist) {
            out[at] = out[at - 1];
            --at;
        }
        out[at] = i;
        if (count < cap) ++count;
    }
    return count;
}

static float draw_age_ms;

void draw_esp_at(const RR_PLAYER* arr, int n, const RR_CAMERA* cam, int vw, int vh,
                 unsigned snapshot_age_ms) {
    draw_age_ms = (float)snapshot_age_ms;
    BR_Config* b = br_get();
    b->telem_cham_n=0;
    if (!b->enabled) return;
    /* The screen-space FOV circle does not depend on a player or camera. */
    if (!arr || !cam || !cam->valid || n < 0) n = 0;

    float line_w = (float)(b->line_w < 1 ? 1 : (b->line_w > 4 ? 4 : b->line_w));
    if (vw < 16 || vh < 16) return;
    if (n>RR_MAX_PLAYERS) n=RR_MAX_PLAYERS;

    if ((b->cham_on || b->vehicle_chams) && n>0) {
        /* Always put vehicles behind player chams, regardless of roster order. */
        if (b->vehicle_chams) for (int i=0;i<n;++i) {
            const RR_PLAYER* p=&arr[i];
            if (!p->valid || !p->is_vehicle || !p->vehicle_cham_valid ||
                (b->max_distance>0 && p->dist>(float)b->max_distance/100.0f)) continue;
            if (cham_too_small(p, cam, vh)) continue;
            draw_vehicle_cham(p, cam, vw, vh);
        }
        gpu_mesh_flush();
        if (b->cham_on) {
            int order[RR_CHAM_BUDGET];
            int chosen = nearest_cham_players(arr, n, b, cam, vw, vh, order, RR_CHAM_BUDGET);
            for (int k=0;k<chosen;++k) {
                const RR_PLAYER* p=&arr[order[k]];
                if (mesh_highlight(p,cam,vw,vh,player_color(p))) {
                    ++b->telem_cham_n;
                }
            }
        }
        gpu_mesh_flush();
    }

    if (b->models_on) {
        draw_model_layer(arr, n, b, cam, vw, vh);
        gpu_mesh_flush();
    }

    if (b->show_self) {
        const RR_PLAYER* self = NULL;
        for (int i = 0; i < n; ++i) if (arr[i].valid && arr[i].local) { self = &arr[i]; break; }
        gpu_font(12.0f);
        r_text(12.0f, 12.0f, !self ? "SELF: unavailable" :
               self->hidden_in_object ? "SELF: hiding object detected" : "SELF: no hiding object detected",
               RRGB(227, 215, 252), RT_LEFT | RT_OUTLINE);
    }
    int drawn = 0;
    for (int i = 0; i < n; i++) {
        /* Apply the player drawing budget while walking the mixed snapshot. */
        if (drawn >= RR_MAX_PLAYERS) continue;
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || (p->local && !b->show_self)) continue;
        if (!rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        /* Menu settings are stored in centimetres; positions use metres. */
        if (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f) continue;
        if (!player_on_screen(p, cam, vw, vh)) continue;

        if (p->is_loot) {
            int visible = (p->is_loot == 1 && b->show_loot) ||
                          (p->is_loot == 2 && b->show_loot_nodes) ||
                          world_marker_visible(p, b);
            if (visible && (p->is_loot > 2 || br_loot_rarity_visible(b, p->loot_rarity)))
                draw_loot(p, cam, vw, vh);
            continue;
        }
        if (p->is_vehicle) {
            if (b->show_vehicle_markers) {
                float x, y;
                if (game_w2s(cam, &p->pos, vw, vh, &x, &y)) {
                    char label[RR_NAME_MAX + 32];
                    const char* name = p->name[0] ? p->name : (p->is_vehicle == 2 ? "Helicopter" : "Car");
                    RGBA color = RRGB(255, 214, 110);
                    r_fill_ellipse(x, y, 4.0f, 4.0f, color);
                    if (vehicle_icon(name, x - 40.0f, y + 6.0f, 80.0f, 40.0f)) {
                        if (b->show_vehicle_occupants && p->occupants_known)
                            snprintf(label, sizeof label, "[%d] %.0f m", p->occupants, p->dist);
                        else snprintf(label, sizeof label, "%.0f m", p->dist);
                        gpu_font(11.0f); r_text(x, y + 44.0f, label, color, RT_CENTER | RT_OUTLINE);
                    } else {
                        /* Unknown models use a generic label instead of a raw ID. */
                        const char* fallback = p->is_vehicle == 2 ? "Helicopter" : "Vehicle";
                        if (b->show_vehicle_occupants && p->occupants_known)
                            snprintf(label, sizeof label, "%s [%d] (%.0f m)", fallback, p->occupants, p->dist);
                        else snprintf(label, sizeof label, "%s (%.0f m)", fallback, p->dist);
                        gpu_font(12.0f); r_text(x, y + 6.0f, label, color, RT_CENTER | RT_OUTLINE);
                    }
                }
            }
            continue;
        }

        RR_PLAYER visual;
        if (p->cham_valid && p->cham_rig && p->cham_sample_at && (!p->inveh || p->full_rig)) {
            const CHAM_VISUAL_POSE* pose = cham_visual_pose(p);
            visual = *p;
            visual.pos = pose->anchors[0];
            visual.head = pose->anchors[1];
            memcpy(visual.bone, &pose->anchors[2], sizeof(visual.bone));
            p = &visual;
        }
        /* Lead the whole visual body by the same delta so the box, head dot
         * and skeleton stay coherent. */
        RR_V3 lead;
        draw_lead(p, draw_age_ms, &lead);
        if (lead.x != 0.0f || lead.y != 0.0f || lead.z != 0.0f) {
            if (p != &visual) { visual = *p; p = &visual; }
            visual.pos.x += lead.x; visual.pos.y += lead.y; visual.pos.z += lead.z;
            visual.head.x += lead.x; visual.head.y += lead.y; visual.head.z += lead.z;
            int bones = visual.nbones > 0 && visual.nbones <= RR_MAX_BONES ? visual.nbones : 0;
            for (int b = 0; b < bones; ++b) {
                visual.bone[b][0] += lead.x;
                visual.bone[b][1] += lead.y;
                visual.bone[b][2] += lead.z;
            }
        }

        float fx = NAN, fy = NAN, hx = NAN, hy = NAN;
        /* Without a usable rig, estimate a seated body at 1.45 m and widen the
         * box to match the vehicle marker.
         */
        RR_V3 top = p->head;
        /* A stale or badly resolved rig can put the head several metres above
         * the feet; that looked like boxes floating in the sky. Clamp to a
         * plausible human height before projecting. */
        {
            float hh = top.y - p->pos.y;
            if (!isfinite(hh) || hh < 0.2f || hh > 2.4f) {
                top.x = p->pos.x;
                top.y = p->pos.y + (p->crouch == 1 ? 1.05f : 1.75f);
                top.z = p->pos.z;
            }
        }
        /* Use the resolved head joint for seated players when available; the
         * fixed-height fallback can place the marker above the vehicle roof. */
        if (p->inveh && !p->full_rig) { top.x = p->pos.x; top.y = p->pos.y + 1.45f; top.z = p->pos.z; }
        int feet_ok = game_w2s(cam, &p->pos, vw, vh, &fx, &fy);
        int head_ok = game_w2s(cam, &top, vw, vh, &hx, &hy);
        if ((!feet_ok && !head_ok) || !isfinite(fx) || !isfinite(fy) || !isfinite(hx) || !isfinite(hy)) continue;

        float bh = fabsf(fy - hy);
        if (bh < 4.0f) bh = 4.0f;
        if (p->inveh && bh > 420.0f) bh = 420.0f;
        float bw = bh * (p->inveh ? 1.30f : 0.52f) + fabsf(hx - fx);
        float bx = (fx + hx) * 0.5f - bw * 0.5f;
        float by = fminf(hy, fy);
        if (bx < -200 || bx > vw + 200 || by < -200 || by > vh + 200) continue;

        RGBA col = player_color(p);
        if (p->dead) {
            /* downed: dim, but still visible */
            int a = 255 * 60 / 100;
            col = (col & 0x00FFFFFFu) | ((uint32_t)a << 24);
        }


        if (b->show_box) {
            corner_box(bx, by, bw, bh, col, line_w);
        }
        if (b->show_head) {
            /* Clamp the head-dot radius so nearby players do not produce oversized
             * markers.
             */
            float r = bw * 0.11f;
            if (r < 2.0f) r = 2.0f;
            if (r > 9.0f) r = 9.0f;
            r_fill_ellipse(hx, hy, r, r, col);
        }
        if (b->show_skeleton && (!p->inveh || p->full_rig) && !p->hidden_in_object &&
            (b->skel_distance <= 0 || p->dist <= (float)b->skel_distance / 100.0f)) {
            gpu_pen(col, line_w);
            if (p->full_rig && p->nbones == RR_CHAM_BONES) {
                draw_full_skeleton(p,cam,vw,vh);
            } else if (p->nbones > 1) {
                /* spine chain and head from the animated SkeletonModel rig */
                for (int k = 0; k + 1 < p->nbones; k++) {
                    float ax, ay, bx2, by2;
                    if (!game_w2s(cam, (const RR_V3*)p->bone[k], vw, vh, &ax, &ay)) continue;
                    if (!game_w2s(cam, (const RR_V3*)p->bone[k + 1], vw, vh, &bx2, &by2)) continue;
                    r_line(ax, ay, bx2, by2);
                }
                float hxx, hyy;
                if (game_w2s(cam, (const RR_V3*)p->bone[p->nbones - 1], vw, vh, &hxx, &hyy)) {
                    float r = fabsf(fy - hyy) * 0.075f;
                    if (r < 2.5f) r = 2.5f;
                    if (r > 11.0f) r = 11.0f;
                    r_fill_ellipse(hxx, hyy - r * 0.5f, r, r, col);
                }
            } else {
                /* no rig data yet: two-segment torso fallback */
                float mid = by + bh * 0.55f;
                r_line(fx, by + bh * 0.10f, fx, mid);
                r_line(fx, mid, fx, by + bh);
                r_line(fx - bw * 0.30f, mid, fx + bw * 0.30f, mid);
            }
        }        int near_player = (p->dist < 120.0f);
        if (b->show_name && (p->role[0] || p->relationships) && near_player) {
            const char* rt = "CITIZEN";
            if (p->relationships == (RR_REL_CLAN | RR_REL_POLICE)) rt = "CLAN / POLICE";
            else if (p->relationships & RR_REL_CLAN) rt = "CLAN MEMBER";
            else if (p->relationships & RR_REL_POLICE) rt = "POLICE COWORKER";
            else if (strstr(p->role, "cop")) rt = "COP";
            else if (strstr(p->role, "robber")) rt = "ROBBER";
            else if (strstr(p->role, "hubber")) rt = "CIVILIAN";
            else if (!strstr(p->role, "citizen")) rt = 0;
            if (rt) {
                /* Draw a filled role badge: blue for cops, red for robbers, green for citizens. */
                gpu_font(13.0f);
                float tw = r_text_width(rt) + 12.0f;
                float th = 16.0f;
                float cyb = by - 34.0f;
                RGBA bg = (col & 0x00FFFFFFu) | (170u << 24);
                r_fill_ellipse(fx, cyb, tw * 0.5f, th * 0.5f, bg);
                r_text(fx, cyb - 7.0f, rt, RRGB(10, 12, 16), RT_CENTER);
            }
        }
        if (b->show_name) {
            char label[RR_NAME_MAX];
            if (p->local) fmt_copy(label, sizeof(label), "YOU", 0);
            else if (p->name[0]) fmt_copy(label, sizeof(label), p->name, 0);
            else if (p->id) { label[0] = 0x23; fmt_num(label + 1, sizeof(label) - 1, (unsigned)p->id, 0); }
            else label[0] = 0;
            if (label[0]) {
                gpu_font(12.0f);
                r_text(fx, by - 15.0f, label, slot_color(6), RT_CENTER | RT_OUTLINE);
            }
        }
        if (p->hidden_in_object) {
            gpu_font(12.0f);
            r_text(fx, by - 49.0f, p->hidden_in_object == 2 ? "POSSIBLY HIDING" : "HIDING", col, RT_CENTER | RT_OUTLINE);
        }
        if (p->inveh) {
            if (!vehicle_icon(p->veh, fx - 32.0f, by - 71.0f, 64.0f, 32.0f)) {
                gpu_font(12.0f);
                r_text(fx, by - 49.0f, "IN VEHICLE", col, RT_CENTER | RT_OUTLINE);
            }
        }
        float label_y = by + bh + 2.0f;
        if (b->show_distance) {
            char buf[32];
            fmt_num(buf, sizeof(buf), (unsigned)(p->dist + 0.5f), " m");
            gpu_font(11.0f);
            r_text(fx, label_y, buf, slot_color(8), RT_CENTER | RT_OUTLINE);
            label_y += 12.0f;
        }
        if (b->show_weapon && p->weapon[0]) {
            if (r_hud_icon(p->weapon, fx - 27.0f, label_y, 54.0f, 24.0f)) {
                label_y += 26.0f;
            } else {
                /* Keep the readable family name when no matching icon exists. */
                char wbuf[24];
                size_t k = 0;
                for (const char* s = p->weapon; *s && k < sizeof(wbuf) - 1; s++) {
                    if (*s == '_') break;
                    wbuf[k++] = (char)toupper((unsigned char)*s);
                }
                wbuf[k] = 0;
                gpu_font(10.0f);
                r_text(fx, label_y, wbuf, slot_color(7), RT_CENTER | RT_OUTLINE);
                label_y += 11.0f;
            }
        }
        if (b->show_health && p->health >= 0) {
            char health[32];
            snprintf(health, sizeof health, "HP: %d", p->health);
            gpu_font(10.0f);
            r_text(fx, label_y, health, slot_color(6), RT_CENTER | RT_OUTLINE);
            label_y += 11.0f;
        }
        if (b->show_crouch && p->crouch == 1) {
            gpu_font(10.0f);
            r_text(fx, label_y, "CROUCHING", slot_color(6), RT_CENTER | RT_OUTLINE);
            label_y += 11.0f;
        }
        if (b->show_armor && p->armor == 1) {
            gpu_font(9.0f);
            r_text(fx + bw * 0.5f + 3.0f, by + 2.0f, "ARMOR", slot_color(9), RT_LEFT | RT_OUTLINE);
        }
        if (p->dead) {
            gpu_font(10.0f);
            r_text(fx, by + bh * 0.5f, "DOWN", slot_color(5), RT_CENTER | RT_OUTLINE);
        }
        drawn++;
    }

    /* Aim-assist FOV circle: same circle that defines the capture zone. */
    if (b->aa_on && b->aa_show_fov) {
        int r = b->aa_fov_px;
        if (r < 10) r = 10;
        if (r > 1200) r = 1200;
        r_ellipse((float)vw * 0.5f, (float)vh * 0.5f, (float)r, (float)r,
                  slot_color(14), 1.0f);
    }
    if (b->radar_on && n > 0) draw_radar(arr, n, cam, vw, vh, b);

    if (b->show_houses || b->show_house_money || b->show_house_security) {
        const RR_PLAYER* marker = focused_property(arr, n, cam, vw, vh);
        if (marker) draw_property_card(marker, vw, b);
    }


    b->telem_targets = drawn;
}

/* Offline callers (demo/self-test) have no publish age. */
void draw_esp(const RR_PLAYER* arr, int n, const RR_CAMERA* cam, int vw, int vh) {
    draw_esp_at(arr, n, cam, vw, vh, 0);
}











