/* rr_models.c - registry and drop-in loader for the local model layer.
 *
 * Sources, in the order the menu lists them:
 *   1. the hulls of vehicles the game already exposes (rr_vehicle_cham_model.h),
 *   2. the CC0 pack baked into the binary by tools/obj2cham.py,
 *   3. any .obj file the user drops into the models folder next to the overlay.
 *
 * A downloaded model is re-based and simplified here at load time: arbitrary
 * units become millimetres, the up axis becomes Y, the origin moves to the
 * wheel line and the triangle count is reduced to what this renderer draws.
 * Everything happens on our own copy of the numbers; the game is never asked
 * for anything and never learns that a model was chosen.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#include "rr_models.h"
#include "rr_model_pack.h"

#define MODEL_FACES_TARGET 320   /* pool holds 384; matches the baked pack budget */
#define MODEL_OBJ_LIMIT    (8 * 1024 * 1024)

static RR_MODEL g_models[RR_MODEL_MAX];
static volatile LONG g_models_count;
static volatile LONG g_models_scanned;
static short g_pool_positions[RR_MODEL_MAX][3 * RR_MODEL_MAX_VERTICES];
static unsigned short g_pool_triangles[RR_MODEL_MAX][3 * RR_MODEL_MAX_FACES];

/* --------------------------------------------------------------------------
 * Registry
 * -------------------------------------------------------------------------- */
int rr_models_count(void) { return (int)InterlockedCompareExchange(&g_models_count, 0, 0); }

const RR_MODEL* rr_models_get(int id) {
    int count = rr_models_count();
    if (id < 1 || id > count || id > RR_MODEL_MAX) return NULL;
    const RR_MODEL* model = &g_models[id - 1];
    if (model->source == RR_MODEL_SRC_CHAR) return model;   /* skinned in code, no pool */
    return model->mesh.positions && model->mesh.triangles && model->mesh.vertices > 0 ? model : NULL;
}

int rr_models_label(int id, char* out, int cap) {
    const RR_MODEL* model = rr_models_get(id);
    if (!out || cap <= 0) return 0;
    out[0] = '\0';
    if (!model) return 0;
    _snprintf(out, cap - 1, "%s", model->label);
    out[cap - 1] = '\0';
    return 1;
}

static int model_add(const char* label, int source, const short* positions,
                     const unsigned short* triangles, int vertices, int faces) {
    int count = rr_models_count();
    if (count >= RR_MODEL_MAX || vertices < 3 || faces < 1 ||
        vertices > RR_MODEL_MAX_VERTICES || faces > RR_MODEL_MAX_FACES) return 0;
    RR_MODEL* slot = &g_models[count];
    _snprintf(slot->label, sizeof(slot->label) - 1, "%s", label ? label : "?");
    slot->label[sizeof(slot->label) - 1] = '\0';
    slot->source = source;
    slot->mesh.name = slot->label;
    slot->mesh.positions = positions;
    slot->mesh.triangles = triangles;
    slot->mesh.vertices = vertices;
    slot->mesh.faces = faces;
    InterlockedExchange(&g_models_count, count + 1);
    return 1;
}

/* Characters are skinned to the game's live rig at draw time (rr_draw.c), so
 * they carry no mesh of their own - only a label and a palette index. */
static int model_add_character(const char* label, int variant) {
    int count = rr_models_count();
    if (count >= RR_MODEL_MAX) return 0;
    RR_MODEL* slot = &g_models[count];
    _snprintf(slot->label, sizeof(slot->label) - 1, "%s", label);
    slot->label[sizeof(slot->label) - 1] = '\0';
    slot->source = RR_MODEL_SRC_CHAR;
    slot->variant = variant;
    memset(&slot->mesh, 0, sizeof(slot->mesh));
    InterlockedExchange(&g_models_count, count + 1);
    return 1;
}

/* --------------------------------------------------------------------------
 * Growable arrays for parsing
 * -------------------------------------------------------------------------- */
typedef struct { unsigned char* data; int count, size, stride; } GROW;

static int grow_init(GROW* g, int stride, int capacity) {
    g->stride = stride;
    g->count = 0;
    g->size = capacity;
    g->data = (unsigned char*)malloc((size_t)stride * capacity);
    return g->data != 0;
}

static int grow_push(GROW* g, const void* item) {
    if (g->count >= g->size) {
        int want = g->size * 2;
        unsigned char* bigger = (unsigned char*)realloc(g->data, (size_t)g->stride * want);
        if (!bigger) return 0;
        g->data = bigger;
        g->size = want;
    }
    memcpy(g->data + (size_t)g->count * g->stride, item, g->stride);
    ++g->count;
    return 1;
}

static void grow_free(GROW* g) { free(g->data); g->data = 0; g->count = g->size = 0; }

/* --------------------------------------------------------------------------
 * OBJ parsing
 * -------------------------------------------------------------------------- */
static int obj_parse(const char* path, GROW* verts, GROW* faces) {
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 8 || size.QuadPart > MODEL_OBJ_LIMIT) {
        CloseHandle(file);
        return 0;
    }
    char* text = (char*)malloc((size_t)size.QuadPart + 1);
    DWORD read = 0;
    if (!text || !ReadFile(file, text, (DWORD)size.QuadPart, &read, NULL) || read == 0) {
        free(text);
        CloseHandle(file);
        return 0;
    }
    CloseHandle(file);
    text[read] = '\0';

    int poly[64];
    char* line = text;
    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next++ = '\0';
        while (*line == '\r' || *line == ' ') ++line;
        if (line[0] == 'v' && line[1] == ' ') {
            float point[3];
            if (sscanf(line + 2, "%f %f %f", &point[0], &point[1], &point[2]) == 3)
                grow_push(verts, point);
        } else if (line[0] == 'f' && line[1] == ' ') {
            int count = 0;
            char* cursor = line + 2;
            while (*cursor && count < (int)(sizeof(poly) / sizeof(poly[0]))) {
                while (*cursor == ' ' || *cursor == '\t') ++cursor;
                if (!*cursor) break;
                char* end = 0;
                long index = strtol(cursor, &end, 10);
                if (end == cursor) break;
                cursor = end;
                while (*cursor && *cursor != ' ' && *cursor != '\t') ++cursor;  /* skip /vt/vn */
                if (index < 0) index = verts->count + index; else --index;
                if (index >= 0 && index < verts->count) poly[count++] = (int)index;
            }
            for (int i = 2; i < count; ++i) {
                int triangle[3] = { poly[0], poly[i - 1], poly[i] };
                grow_push(faces, triangle);
            }
        }
        line = next;
    }
    free(text);
    return verts->count >= 3 && faces->count >= 1;
}

/* --------------------------------------------------------------------------
 * Simplification: snap positions to a cubic grid, drop collapsed faces
 * -------------------------------------------------------------------------- */
typedef struct { int cell[3]; int out; } CCELL;
typedef struct { float sum[3]; int n; } CPOS;
typedef struct { int index[3]; int used; } CFACE;

static unsigned cell_hash(int x, int y, int z) {
    unsigned h = (unsigned)x * 1973u + (unsigned)y * 9277u + (unsigned)z * 26699u;
    h ^= h >> 13;
    return h;
}

static int cluster(const float* verts, int vertices, const int* faces, int face_count,
                   float cell, short* out_positions, unsigned short* out_triangles,
                   int* io_vertices, int* io_faces) {
    int table = 1;
    while (table < vertices * 4 && table < (1 << 21)) table <<= 1;
    CCELL* cells = (CCELL*)calloc(table, sizeof(CCELL));
    CPOS* sums = (CPOS*)calloc(vertices > 0 ? (size_t)vertices : 1, sizeof(CPOS));
    int* remap = (int*)malloc(sizeof(int) * (size_t)(vertices > 0 ? vertices : 1));
    CFACE* seen = (CFACE*)calloc(table, sizeof(CFACE));
    int made = 0, taken = 0, overflow = 0;
    float inv = 1.0f / (cell > 0.0f ? cell : 1.0f);
    if (cells && sums && remap && seen) {
        /* out < 0 marks an empty slot. */
        memset(cells, 0xFF, sizeof(CCELL) * (size_t)table);

        for (int i = 0; i < vertices; ++i) {
            const float* v = verts + 3 * i;
            int cx = (int)lroundf(v[0] * inv), cy = (int)lroundf(v[1] * inv), cz = (int)lroundf(v[2] * inv);
            unsigned slot = cell_hash(cx, cy, cz) & (unsigned)(table - 1);
            remap[i] = -1;
            for (int probe = 0; probe < table; ++probe) {
                CCELL* entry = &cells[slot];
                if (entry->out < 0) {
                    if (made >= *io_vertices) { overflow = 1; break; }   /* grid too fine */
                    entry->cell[0] = cx; entry->cell[1] = cy; entry->cell[2] = cz;
                    entry->out = made;
                    sums[made].sum[0] = v[0]; sums[made].sum[1] = v[1]; sums[made].sum[2] = v[2];
                    sums[made].n = 1;
                    remap[i] = made;
                    ++made;
                    break;
                }
                if (entry->cell[0] == cx && entry->cell[1] == cy && entry->cell[2] == cz) {
                    CPOS* total = &sums[entry->out];
                    total->sum[0] += v[0]; total->sum[1] += v[1]; total->sum[2] += v[2];
                    ++total->n;
                    remap[i] = entry->out;
                    break;
                }
                slot = (slot + 1) & (unsigned)(table - 1);
            }
        }
        for (int i = 0; i < made; ++i) {
            const CPOS* total = &sums[i];
            float divisor = (float)(total->n > 0 ? total->n : 1);
            for (int axis = 0; axis < 3; ++axis) {
                int value = (int)lroundf(total->sum[axis] / divisor * 1000.0f);
                if (value < -32767) value = -32767;
                if (value > 32767) value = 32767;
                out_positions[3 * i + axis] = (short)value;
            }
        }
        for (int i = 0; i < face_count && taken < *io_faces; ++i) {
            int a = remap[faces[3 * i + 0]], b = remap[faces[3 * i + 1]], c = remap[faces[3 * i + 2]];
            if (a < 0 || b < 0 || c < 0) continue;
            if (a == b || b == c || a == c) continue;
            int low = a < b ? (a < c ? a : c) : (b < c ? b : c);
            int high = a > b ? (a > c ? a : c) : (b > c ? b : c);
            int middle = a + b + c - low - high;
            unsigned slot = cell_hash(low, middle, high) & (unsigned)(table - 1);
            int duplicate = 0, place = -1;
            for (int probe = 0; probe < table; ++probe) {
                CFACE* entry = &seen[slot];
                if (!entry->used) { place = (int)slot; break; }
                if (entry->index[0] == low && entry->index[1] == middle && entry->index[2] == high) {
                    duplicate = 1;
                    break;
                }
                slot = (slot + 1) & (unsigned)(table - 1);
            }
            if (duplicate || place < 0) continue;
            seen[place].used = 1;
            seen[place].index[0] = low; seen[place].index[1] = middle; seen[place].index[2] = high;
            out_triangles[3 * taken + 0] = (unsigned short)a;
            out_triangles[3 * taken + 1] = (unsigned short)b;
            out_triangles[3 * taken + 2] = (unsigned short)c;
            ++taken;
        }
    }
    free(cells); free(sums); free(remap); free(seen);
    *io_vertices = made;
    *io_faces = taken;
    return !overflow && made >= 3 && taken >= 1;
}

static void model_bounds(const float* verts, int n, float* lo, float* hi) {
    lo[0] = lo[1] = lo[2] = 1e30f;
    hi[0] = hi[1] = hi[2] = -1e30f;
    for (int i = 0; i < n; ++i)
        for (int axis = 0; axis < 3; ++axis) {
            float value = verts[3 * i + axis];
            if (value < lo[axis]) lo[axis] = value;
            if (value > hi[axis]) hi[axis] = value;
        }
}

/* Re-base an arbitrary model onto the hull convention: Y up, +Z forward,
 * centred in X/Z, lowest point on the wheel line, sized in metres. */
static void model_fit(float* verts, int n, int up_is_z, float target_length) {
    float lo[3], hi[3];
    model_bounds(verts, n, lo, hi);
    if (up_is_z) {
        for (int i = 0; i < n; ++i) {
            float x = verts[3 * i + 0], y = verts[3 * i + 1], z = verts[3 * i + 2];
            verts[3 * i + 0] = -x;
            verts[3 * i + 1] = z;
            verts[3 * i + 2] = y;
        }
        model_bounds(verts, n, lo, hi);
    }
    if (hi[0] - lo[0] > hi[2] - lo[2]) {   /* length must run along +Z, not X */
        for (int i = 0; i < n; ++i) {
            float x = verts[3 * i + 0], z = verts[3 * i + 2];
            verts[3 * i + 0] = z;
            verts[3 * i + 2] = -x;
        }
        model_bounds(verts, n, lo, hi);
    }
    float length_x = hi[0] - lo[0], length_z = hi[2] - lo[2], length_y = hi[1] - lo[1];
    float longest = length_x > length_z ? length_x : length_z;
    if (longest <= 0.001f) longest = length_y > 0.001f ? length_y : 1.0f;
    float unit = (target_length > 0.01f ? target_length : 4.6f) / longest;
    float centre_x = (lo[0] + hi[0]) * 0.5f, centre_z = (lo[2] + hi[2]) * 0.5f;
    for (int i = 0; i < n; ++i) {
        verts[3 * i + 0] = (verts[3 * i + 0] - centre_x) * unit;
        verts[3 * i + 1] = (verts[3 * i + 1] - lo[1]) * unit;
        verts[3 * i + 2] = (verts[3 * i + 2] - centre_z) * unit;
    }
}

/* Clustering moves vertices to cluster centroids, which lifts the wheel line a
 * couple of decimetres and shifts the hull off centre. Re-seat it. */
static void model_settle_mm(short* positions, int vertices) {
    if (vertices < 1) return;
    int min_x = positions[0], max_x = positions[0], min_y = positions[1], max_y = positions[1];
    int min_z = positions[2], max_z = positions[2];
    for (int i = 1; i < vertices; ++i) {
        short* v = positions + 3 * i;
        if (v[0] < min_x) min_x = v[0];
        if (v[0] > max_x) max_x = v[0];
        if (v[1] < min_y) min_y = v[1];
        if (v[1] > max_y) max_y = v[1];
        if (v[2] < min_z) min_z = v[2];
        if (v[2] > max_z) max_z = v[2];
    }
    int shift_x = -(min_x + max_x) / 2, shift_y = -min_y, shift_z = -(min_z + max_z) / 2;
    for (int i = 0; i < vertices; ++i) {
        short* v = positions + 3 * i;
        v[0] = (short)(v[0] + shift_x);
        v[1] = (short)(v[1] + shift_y);
        v[2] = (short)(v[2] + shift_z);
    }
}

/* Optional sidecar next to the OBJ: name=..., len=..., up=y|z */
static void model_sidecar(const char* obj_path, char* name, int cap, float* length, int* up_is_z) {
    char path[MAX_PATH];
    _snprintf(path, sizeof(path) - 1, "%s", obj_path);
    path[sizeof(path) - 1] = '\0';
    char* dot = strrchr(path, '.');
    if (dot) *dot = '\0';
    strncat(path, ".txt", sizeof(path) - strlen(path) - 1);
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* equal = strchr(line, '=');
        if (!equal) continue;
        *equal++ = '\0';
        while (*equal == ' ' || *equal == '\t') ++equal;
        if (line[0] == 'n' && line[1] == 'a' && line[2] == 'm' && line[3] == 'e') {
            char* end = equal + strlen(equal) - 1;
            while (end > equal && (*end == '\r' || *end == '\n' || *end == ' ')) *end-- = '\0';
            _snprintf(name, cap - 1, "%s", equal);
            name[cap - 1] = '\0';
        } else if (line[0] == 'l' && line[1] == 'e' && line[2] == 'n') {
            float want = (float)atof(equal);
            if (want > 0.2f && want < 60.0f) *length = want;
        } else if (line[0] == 'u' && line[1] == 'p') {
            *up_is_z = (equal[0] == 'z' || equal[0] == 'Z') ? 1 : 0;
        }
    }
    fclose(f);
}

static int model_load_obj(const char* path, int slot, const char* fallback_label) {
    if (slot < 0 || slot >= RR_MODEL_MAX) return 0;
    GROW verts, faces;
    if (!grow_init(&verts, (int)(sizeof(float) * 3), 1024) ||
        !grow_init(&faces, (int)(sizeof(int) * 3), 1024)) {
        grow_free(&verts);
        grow_free(&faces);
        return 0;
    }
    int parsed = obj_parse(path, &verts, &faces);
    if (!parsed) {
        grow_free(&verts);
        grow_free(&faces);
        return 0;
    }
    char label[RR_MODEL_LABEL];
    _snprintf(label, sizeof(label) - 1, "Model: %s", fallback_label ? fallback_label : "?");
    label[sizeof(label) - 1] = '\0';
    char custom[RR_MODEL_LABEL];
    custom[0] = '\0';
    float length = 4.6f;
    int up_is_z = 0;
    model_sidecar(path, custom, sizeof(custom), &length, &up_is_z);
    if (custom[0]) {
        _snprintf(label, sizeof(label) - 1, "Model: %s", custom);
        label[sizeof(label) - 1] = '\0';
    }
    if (!up_is_z) {
        /* A car is long and flat; when the Y span dominates, the file is Z up. */
        float lo[3], hi[3];
        model_bounds((const float*)verts.data, verts.count, lo, hi);
        float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
        up_is_z = (y > (x > z ? x : z) * 0.85f);
    }
    model_fit((float*)verts.data, verts.count, up_is_z, length);

    float lo[3], hi[3];
    model_bounds((const float*)verts.data, verts.count, lo, hi);
    float diagonal = sqrtf((hi[0] - lo[0]) * (hi[0] - lo[0]) +
                           (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                           (hi[2] - lo[2]) * (hi[2] - lo[2]));
    if (!(diagonal > 0.01f)) diagonal = 1.0f;

    short* positions = g_pool_positions[slot];
    unsigned short* triangles = g_pool_triangles[slot];
    int vertices = RR_MODEL_MAX_VERTICES, face_count = RR_MODEL_MAX_FACES;
    int ok = 0;
    /* Finest grid first, coarsen only as far as the pools require; this mirrors
     * tools/obj2cham.py so a dropped .obj matches its baked equivalent. */
    float cell = diagonal / 512.0f;
    for (int step = 0; step < 48; ++step) {
        vertices = RR_MODEL_MAX_VERTICES;
        face_count = RR_MODEL_MAX_FACES;
        ok = cluster((const float*)verts.data, verts.count, (const int*)faces.data, faces.count,
                     cell, positions, triangles, &vertices, &face_count);
        if (ok && face_count <= MODEL_FACES_TARGET) break;
        cell *= 1.25f;
    }
    grow_free(&verts);
    grow_free(&faces);
    if (!ok) return 0;
    model_settle_mm(positions, vertices);
    return model_add(label, RR_MODEL_SRC_USER, positions, triangles, vertices, face_count);
}

/* --------------------------------------------------------------------------
 * Folder and scan
 * -------------------------------------------------------------------------- */
int rr_models_dir(char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = '\0';
    char root[MAX_PATH];
    DWORD length = GetModuleFileNameA(NULL, root, (DWORD)sizeof(root) - 1);
    if (!length || length >= sizeof(root) - 1) return 0;
    root[length] = '\0';
    char* slash = strrchr(root, '\\');
    if (slash) *slash = '\0';
    _snprintf(out, cap - 1, "%s\\%s", root, RR_MODEL_DIR_NAME);
    out[cap - 1] = '\0';
    if (!CreateDirectoryA(out, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return 0;
    return 1;
}

static int label_order(const char* left, const char* right) { return _stricmp(left, right); }

static int scan_user_models(void) {
    char folder[MAX_PATH];
    if (!rr_models_dir(folder, sizeof(folder))) return 0;
    char pattern[MAX_PATH];
    _snprintf(pattern, sizeof(pattern) - 1, "%s\\*.obj", folder);
    pattern[sizeof(pattern) - 1] = '\0';

    static char names[RR_MODEL_MAX][RR_MODEL_LABEL];
    static char paths[RR_MODEL_MAX][MAX_PATH];
    int found = 0;
    WIN32_FIND_DATAA data;
    HANDLE search = FindFirstFileA(pattern, &data);
    if (search == INVALID_HANDLE_VALUE) return 0;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (data.cFileName[0] == '.') continue;
        char* dot = strrchr(data.cFileName, '.');
        char stem[RR_MODEL_LABEL];
        size_t keep = dot ? (size_t)(dot - data.cFileName) : strlen(data.cFileName);
        if (keep >= sizeof(stem)) keep = sizeof(stem) - 1;
        memcpy(stem, data.cFileName, keep);
        stem[keep] = '\0';
        for (char* c = stem; *c; ++c) if (*c == '_' || *c == '-') *c = ' ';
        _snprintf(names[found], RR_MODEL_LABEL - 1, "%s", stem);
        names[found][RR_MODEL_LABEL - 1] = '\0';
        _snprintf(paths[found], MAX_PATH - 1, "%s\\%s", folder, data.cFileName);
        paths[found][MAX_PATH - 1] = '\0';
        ++found;
    } while (found < RR_MODEL_MAX && FindNextFileA(search, &data));
    FindClose(search);

    /* Alphabetical order: the menu stores a numeric id, so a saved choice keeps
     * pointing at the same model when another file is dropped in. */
    for (int i = 1; i < found; ++i) {
        for (int j = i; j > 0 && label_order(names[j], names[j - 1]) < 0; --j) {
            char temp_name[RR_MODEL_LABEL];
            char temp_path[MAX_PATH];
            memcpy(temp_name, names[j], sizeof(temp_name));
            memcpy(temp_path, paths[j], sizeof(temp_path));
            memcpy(names[j], names[j - 1], sizeof(names[j]));
            memcpy(paths[j], paths[j - 1], sizeof(paths[j]));
            memcpy(names[j - 1], temp_name, sizeof(names[j - 1]));
            memcpy(paths[j - 1], temp_path, sizeof(paths[j - 1]));
        }
    }
    int added = 0;
    for (int i = 0; i < found && rr_models_count() < RR_MODEL_MAX; ++i)
        if (model_load_obj(paths[i], rr_models_count(), names[i])) ++added;
    return added;
}

int rr_models_scan(void) {
    InterlockedExchange(&g_models_count, 0);
    memset(g_models, 0, sizeof(g_models));

    /* Game hulls first, deduplicated: several skins share one mesh. */
    const short* seen[RR_MODEL_MAX];
    int seen_count = 0;
    for (size_t i = 0; i < sizeof(rr_vehicle_meshes) / sizeof(rr_vehicle_meshes[0]); ++i) {
        const RR_VEHICLE_MESH* hull = &rr_vehicle_meshes[i];
        int duplicate = 0;
        for (int k = 0; k < seen_count; ++k)
            if (seen[k] == hull->positions) { duplicate = 1; break; }
        if (duplicate) continue;
        if (seen_count < RR_MODEL_MAX) seen[seen_count++] = hull->positions;
        char label[RR_MODEL_LABEL];
        _snprintf(label, sizeof(label) - 1, "Oyun: %s", hull->name);
        label[sizeof(label) - 1] = '\0';
        if (!model_add(label, RR_MODEL_SRC_GAME, hull->positions, hull->triangles,
                       hull->vertices, hull->faces)) break;
    }
    for (int i = 0; i < RR_MODEL_PACK_COUNT; ++i) {
        const RR_MODEL_SOURCE* entry = &rr_model_pack[i];
        char label[RR_MODEL_LABEL];
        _snprintf(label, sizeof(label) - 1, "Paket: %s", entry->name);
        label[sizeof(label) - 1] = '\0';
        if (!model_add(label, RR_MODEL_SRC_PACK, entry->positions, entry->triangles,
                       entry->vertices, entry->faces)) break;
    }
    /* Skinned characters sit between the pack and the user's own files. */
    static const char* chars[3] = { "Karakter: CJ", "Karakter: Asker", "Karakter: Sivil" };
    for (int i = 0; i < 3 && rr_models_count() < RR_MODEL_MAX; ++i)
        model_add_character(chars[i], i);
    scan_user_models();
    InterlockedExchange(&g_models_scanned, 1);
    return rr_models_count();
}

