/* rr_models.h - local-only vehicle model layer.
 *
 * Every triangle the overlay draws is drawn by our own renderer, so a model
 * picked here exists only on this screen: no game file is touched, no pointer
 * inside the game is changed and nothing is sent to the server.
 */
#ifndef RR_MODELS_H
#define RR_MODELS_H

#include "rr_vehicle_cham_model.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The baked CC0 pack and the game hulls share this shape; the generated header
 * (tools/obj2cham.py) declares its table with the alias below. */
typedef RR_VEHICLE_MESH RR_MODEL_SOURCE;

#define RR_MODEL_MAX            64   /* registry slots, index 0 means "none" */
#define RR_MODEL_LABEL          40
#define RR_MODEL_MAX_VERTICES   384
#define RR_MODEL_MAX_FACES      384
#define RR_MODEL_DIR_NAME       "models"

enum {
    RR_MODEL_SRC_GAME = 0,  /* hull of a vehicle the game already exposes */
    RR_MODEL_SRC_PACK = 1,  /* CC0 pack baked into the binary             */
    RR_MODEL_SRC_USER = 2,  /* .obj dropped into the models folder        */
    RR_MODEL_SRC_CHAR = 3   /* procedural character skinned to the rig    */
};

typedef struct {
    char label[RR_MODEL_LABEL];
    int  source;
    int  variant;             /* RR_MODEL_SRC_CHAR: palette index         */
    RR_VEHICLE_MESH mesh;     /* empty for RR_MODEL_SRC_CHAR              */
} RR_MODEL;

/* Rebuilds the registry from the pack, the game hulls and models\*.obj.
 * Returns the number of selectable models. Safe to call from the menu thread:
 * the table is static, so a frame drawn during a scan may show a half-written
 * model but can never read freed memory. */
int rr_models_scan(void);

/* Number of models published by the last scan. */
int rr_models_count(void);

/* Model for a menu id (1..count), or NULL when the id is not available. */
const RR_MODEL* rr_models_get(int id);

/* Label for a menu id, for the menu list. Returns 0 when unavailable. */
int rr_models_label(int id, char* out, int cap);

/* Full path of the drop folder, created when missing. Returns 0 on failure. */
int rr_models_dir(char* out, int cap);

#ifdef __cplusplus
}
#endif

#endif
