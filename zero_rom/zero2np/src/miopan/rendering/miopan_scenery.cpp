/* The scenery a camera collides with.  See miopan_scenery.h. */

#include "miopan_scenery.h"

#include "../../graphics/graph3d/gra3dSGDData.h"    /* sgdCalcBoneCoordinate */
#include "../../ingame/map/MapLoad.h"               /* MLOAD_HEAD            */
#include "../../ingame/map/MapPut.h"                /* MapPutForEachModel    */
#include "miopan_graph3d.h"                         /* the preset walk       */

#include <libvu0.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace
{
/* The two room buffers of MapLoad.c. */
constexpr int kRoomBuffers = 2;

/* One mesh of a model, in the space of the coordinate it hangs off. */
struct Mesh
{
    int coord = 0;
    std::vector<float> tris;            /* nine floats a triangle */
    float lmin[3] = {};
    float lmax[3] = {};
};

struct Model
{
    std::vector<Mesh> meshes;
};

/* A mesh where it stands this tick. */
struct Piece
{
    const Mesh *mesh;
    float m[4][4];                      /* local to world, rows as the PS2's */
    float inv[3][3];
    float wmin[3];
    float wmax[3];
};

std::unordered_map<const SGDFILEHEADER *, Model> g_models;
std::vector<Piece> g_pieces;

void AddMesh(void *user, int coord, const float *positions, int vertex_count,
             const unsigned int *indices, int index_count)
{
    Mesh mesh;
    mesh.coord = coord;
    mesh.tris.reserve((size_t)(index_count / 3) * 9);
    for (int i = 0; i + 2 < index_count; i += 3)
    {
        float v[9];
        bool usable = true;
        for (int k = 0; k < 3; k++)
        {
            const unsigned int index = indices[i + k];
            if (index >= (unsigned int)vertex_count)
            {
                usable = false;
                break;
            }
            for (int axis = 0; axis < 3; axis++)
            {
                v[k * 3 + axis] = positions[(size_t)index * 3 + axis];
                usable = usable && std::isfinite(v[k * 3 + axis]);
            }
        }
        if (!usable)
        {
            continue;
        }
        for (int k = 0; k < 9; k++)
        {
            const int axis = k % 3;
            const bool first = mesh.tris.size() < 3;
            mesh.lmin[axis] = first ? v[k] : std::min(mesh.lmin[axis], v[k]);
            mesh.lmax[axis] = first ? v[k] : std::max(mesh.lmax[axis], v[k]);
            mesh.tris.push_back(v[k]);
        }
    }
    if (!mesh.tris.empty())
    {
        ((Model *)user)->meshes.push_back(std::move(mesh));
    }
}

const Model &GetModel(SGDFILEHEADER *sgd)
{
    const auto found = g_models.find(sgd);
    if (found != g_models.end())
    {
        return found->second;
    }
    Model &model = g_models[sgd];
    MioPan_Graph3dForEachPresetMesh(sgd, AddMesh, &model);
    return model;
}

/* The inverse of the matrix's 3x3 part, as a world-to-local map.  False when
 * it has none: a model scaled to nothing. */
bool Invert(const float m[4][4], float inv[3][3])
{
    float cofactor[3][3];
    for (int r = 0; r < 3; r++)
    {
        for (int c = 0; c < 3; c++)
        {
            const int r1 = (r + 1) % 3;
            const int r2 = (r + 2) % 3;
            const int c1 = (c + 1) % 3;
            const int c2 = (c + 2) % 3;
            cofactor[r][c] = m[r1][c1] * m[r2][c2] - m[r1][c2] * m[r2][c1];
        }
    }
    const float det = m[0][0] * cofactor[0][0] + m[0][1] * cofactor[0][1] +
                      m[0][2] * cofactor[0][2];
    if (!(std::fabs(det) > 1.0e-12f))
    {
        return false;
    }
    for (int r = 0; r < 3; r++)
    {
        for (int c = 0; c < 3; c++)
        {
            inv[r][c] = cofactor[r][c] / det;
        }
    }
    return true;
}

/* World to a piece's local space; `point` adds the translation. */
void ToLocal(const Piece &piece, const float in[3], bool point, float out[3])
{
    float d[3];
    for (int axis = 0; axis < 3; axis++)
    {
        d[axis] = in[axis] - (point ? piece.m[3][axis] : 0.0f);
    }
    for (int r = 0; r < 3; r++)
    {
        out[r] = piece.inv[r][0] * d[0] + piece.inv[r][1] * d[1] +
                 piece.inv[r][2] * d[2];
    }
}

/* Every mesh of a model whose coordinates have just been worked out. */
void AddModel(SGDFILEHEADER *sgd)
{
    const SGDCOORDINATE *coords = sgd->pCoord;
    for (const Mesh &mesh : GetModel(sgd).meshes)
    {
        Piece piece;
        piece.mesh = &mesh;
        std::memcpy(piece.m, coords[mesh.coord].matLocalWorld, sizeof(piece.m));
        bool finite = true;
        for (int r = 0; r < 4; r++)
        {
            for (int c = 0; c < 3; c++)
            {
                finite = finite && std::isfinite(piece.m[r][c]);
            }
        }
        if (!finite || !Invert(piece.m, piece.inv))
        {
            continue;
        }
        for (int axis = 0; axis < 3; axis++)
        {
            piece.wmin[axis] = piece.wmax[axis] = piece.m[3][axis];
            for (int r = 0; r < 3; r++)
            {
                const float a = piece.m[r][axis] * mesh.lmin[r];
                const float b = piece.m[r][axis] * mesh.lmax[r];
                piece.wmin[axis] += std::min(a, b);
                piece.wmax[axis] += std::max(a, b);
            }
        }
        g_pieces.push_back(piece);
    }
}

bool ValidModel(const SGDFILEHEADER *sgd)
{
    return sgd != nullptr && sgd->uiVersionId == SGD_VALID_VERSIONID &&
           sgd->ucMapFlag != 0 && sgd->uiNumBlock > 1;
}

/* A placed model, its coordinates set as MapDrawObj() sets them.  They are
 * scratch: every draw of the model writes them again first. */
void AddPlaced(u_int *addr, float mat[4][4], void *)
{
    SGDFILEHEADER *sgd = (SGDFILEHEADER *)addr;
    if (!ValidModel(sgd))
    {
        return;
    }
    SGDCOORDINATE *coords = sgd->pCoord;
    sceVu0CopyMatrix(coords->matCoord, mat);
    sgdCalcBoneCoordinate(coords, (int)sgd->uiNumBlock - 1);
    AddModel(sgd);
}

/* Does the segment pass through the box, grown by `grow`? */
bool CrossesBox(const float from[3], const float dir[3], float length,
                const float bmin[3], const float bmax[3], float grow)
{
    float t0 = 0.0f;
    float t1 = length;
    for (int axis = 0; axis < 3; axis++)
    {
        const float lo = bmin[axis] - grow;
        const float hi = bmax[axis] + grow;
        if (std::fabs(dir[axis]) < 1.0e-6f)
        {
            if (from[axis] < lo || from[axis] > hi)
            {
                return false;
            }
            continue;
        }
        const float a = (lo - from[axis]) / dir[axis];
        const float b = (hi - from[axis]) / dir[axis];
        t0 = std::max(t0, std::min(a, b));
        t1 = std::min(t1, std::max(a, b));
        if (t0 > t1)
        {
            return false;
        }
    }
    return true;
}

/* The nearest triangle, either face, along p + d * t for t in [0, best). */
float CastMesh(const Mesh &mesh, const float p[3], const float d[3], float best)
{
    const float *end = mesh.tris.data() + mesh.tris.size();
    for (const float *t = mesh.tris.data(); t != end; t += 9)
    {
        const float e1[3] = {t[3] - t[0], t[4] - t[1], t[5] - t[2]};
        const float e2[3] = {t[6] - t[0], t[7] - t[1], t[8] - t[2]};
        const float h[3] = {d[1] * e2[2] - d[2] * e2[1],
                            d[2] * e2[0] - d[0] * e2[2],
                            d[0] * e2[1] - d[1] * e2[0]};
        const float a = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
        if (std::fabs(a) < 1.0e-12f)
        {
            continue;
        }
        const float f = 1.0f / a;
        const float s[3] = {p[0] - t[0], p[1] - t[1], p[2] - t[2]};
        const float u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
        if (u < 0.0f || u > 1.0f)
        {
            continue;
        }
        const float q[3] = {s[1] * e1[2] - s[2] * e1[1],
                            s[2] * e1[0] - s[0] * e1[2],
                            s[0] * e1[1] - s[1] * e1[0]};
        const float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
        if (v < 0.0f || u + v > 1.0f)
        {
            continue;
        }
        const float hit = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
        if (hit >= 0.0f && hit < best)
        {
            best = hit;
        }
    }
    return best;
}
} // namespace

void MioPan_SceneryGather(void)
{
    g_pieces.clear();
    for (int i = 0; i < kRoomBuffers; i++)
    {
        if (MapLoadCheckDrawFlg(i) == 0)
        {
            continue;
        }
        const MLOAD_HEAD *room = MapLoadGetHeadPtr(i);
        if (room == nullptr || room->labelID < 0)
        {
            continue;
        }
        SGDFILEHEADER *sgd = (SGDFILEHEADER *)room->model_addr;
        /* Not before MapDrawRoomOne() has placed it. */
        if (ValidModel(sgd) && sgd->pCoord->bCalc != 0)
        {
            AddModel(sgd);
        }
    }
    MapPutForEachModel(AddPlaced, nullptr);
}

float MioPan_SceneryCast(const float from[3], const float dir[3], float length,
                         float radius, float thin)
{
    if (!(length > 0.0f))
    {
        return 0.0f;
    }

    /* Two directions across the ray, for the sphere's outer ones. */
    const bool steep = std::fabs(dir[1]) > 0.9f;
    const float ref[3] = {steep ? 1.0f : 0.0f, steep ? 0.0f : 1.0f, 0.0f};
    float side[3] = {dir[1] * ref[2] - dir[2] * ref[1],
                     dir[2] * ref[0] - dir[0] * ref[2],
                     dir[0] * ref[1] - dir[1] * ref[0]};
    const float side_length = std::sqrt(side[0] * side[0] + side[1] * side[1] +
                                        side[2] * side[2]);
    if (!(side_length > 0.0f))
    {
        return length;
    }
    for (float &axis : side)
    {
        axis /= side_length;
    }
    const float up[3] = {dir[1] * side[2] - dir[2] * side[1],
                         dir[2] * side[0] - dir[0] * side[2],
                         dir[0] * side[1] - dir[1] * side[0]};
    constexpr float kOffsets[5][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};

    float best = length;
    for (const Piece &piece : g_pieces)
    {
        if ((piece.wmax[0] - piece.wmin[0] < thin &&
             piece.wmax[2] - piece.wmin[2] < thin) ||
            !CrossesBox(from, dir, best, piece.wmin, piece.wmax, radius))
        {
            continue;
        }
        float local_dir[3];
        ToLocal(piece, dir, false, local_dir);
        for (const float *offset : kOffsets)
        {
            float start[3];
            float local_start[3];
            for (int axis = 0; axis < 3; axis++)
            {
                start[axis] = from[axis] + (side[axis] * offset[0] +
                                            up[axis] * offset[1]) * radius;
            }
            ToLocal(piece, start, true, local_start);
            best = CastMesh(*piece.mesh, local_start, local_dir, best);
        }
    }
    return best;
}

void MioPan_SceneryForget(const SGDFILEHEADER *owner)
{
    const auto found = g_models.find(owner);
    if (found != g_models.end())
    {
        /* The pieces point into the models. */
        g_pieces.clear();
        g_models.erase(found);
    }
}
