/* ==========================================================================
 *  miopan_forecast.cpp  (Mio and the camera between two original frames)
 * ======================================================================== */

#include "miopan_forecast.h"

#include "miopan_step.h"

#include "../../common/variable.h"
#include "../../debug/camera_menu.h"
#include "../../graphics/graph3d/gra3d.h"
#include "../../graphics/graph3d/gra3dSGDData.h"
#include "../../graphics/motion/motion.h"
#include "../../ingame/camera/first_person_camera.h"
#include "../../ingame/camera/map_camera.h"
#include "../../ingame/camera/third_person_camera.h"
#include "../../ingame/enemy/enemy.h"
#include "../../ingame/enemy/fly_ctrl.h"
#include "../../ingame/plyr/player.h"
#include "../../ingame/plyr/plyr_mdl.h"
#include "../../ingame/plyr/sis_mdl.h"
#include "../../ingame/plyr/sister.h"
#include "../../ingame/plyr/unit_ctl.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace
{

/* Past these a camera has cut rather than moved, the renderer's own limits for
 * its smoothing (CameraPairIsCut(), miopan_renderer.cpp). */
constexpr float kCutMove = 300.0f;
constexpr float kCutTurnCos = 0.8660254f;   /* 30 degrees */
constexpr float kCutZoom = 0.15f;

constexpr int kModeFinder = 6;

bool g_forecasting = false;
bool g_camera_moved = false;    /* the renderer looks through a forecast's */
float g_share = 1.0f;

struct Pose
{
    std::vector<float> bones;       /* a 4x4 each */
    std::vector<float> vertices;    /* of cloth and morphs, x, y, z, w each */
};
Pose g_poses[3];

struct Quat
{
    double x, y, z, w;
};

float Lerp(float from, float to, float share)
{
    return from + (to - from) * share;
}

void LerpVector(float *out, const float *from, const float *to, float share)
{
    for (int i = 0; i < 3; i++)
    {
        out[i] = Lerp(from[i], to[i], share);
    }
}

float Distance(const float *a, const float *b)
{
    const float x = a[0] - b[0];
    const float y = a[1] - b[1];
    const float z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

float Turned(float from, float to, float share)
{
    float turn = to - from;
    RotLimitChk(&turn);
    float angle = from + turn * share;
    RotLimitChk(&angle);
    return angle;
}

/* The rows as unit vectors, their lengths apart, right-handed: `mirrored` says
 * the first was turned round for it.  False for what is not a rotation. */
bool Split(const float (*matrix)[4], double rows[3][3], double length[3], bool &mirrored)
{
    for (int i = 0; i < 3; i++)
    {
        length[i] = 0.0;
        for (int j = 0; j < 3; j++)
        {
            rows[i][j] = matrix[i][j];
            length[i] += rows[i][j] * rows[i][j];
        }
        length[i] = std::sqrt(length[i]);
        if (!(length[i] > 1e-6))
        {
            return false;
        }
        for (int j = 0; j < 3; j++)
        {
            rows[i][j] /= length[i];
        }
    }
    const auto dot = [&](int a, int b) {
        return rows[a][0] * rows[b][0] + rows[a][1] * rows[b][1] + rows[a][2] * rows[b][2];
    };
    if (std::fabs(dot(0, 1)) > 0.01 || std::fabs(dot(0, 2)) > 0.01 ||
        std::fabs(dot(1, 2)) > 0.01)
    {
        return false;
    }
    const double side = rows[0][0] * (rows[1][1] * rows[2][2] - rows[1][2] * rows[2][1]) -
                        rows[0][1] * (rows[1][0] * rows[2][2] - rows[1][2] * rows[2][0]) +
                        rows[0][2] * (rows[1][0] * rows[2][1] - rows[1][1] * rows[2][0]);
    mirrored = side < 0.0;
    if (mirrored)
    {
        for (double &value : rows[0])
        {
            value = -value;
        }
    }
    return true;
}

Quat FromRows(const double m[3][3])
{
    Quat q;
    const double trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0.0)
    {
        const double s = std::sqrt(trace + 1.0) * 2.0;
        q = {(m[1][2] - m[2][1]) / s, (m[2][0] - m[0][2]) / s, (m[0][1] - m[1][0]) / s,
             0.25 * s};
    }
    else if (m[0][0] > m[1][1] && m[0][0] > m[2][2])
    {
        const double s = std::sqrt(1.0 + m[0][0] - m[1][1] - m[2][2]) * 2.0;
        q = {0.25 * s, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s,
             (m[1][2] - m[2][1]) / s};
    }
    else if (m[1][1] > m[2][2])
    {
        const double s = std::sqrt(1.0 + m[1][1] - m[0][0] - m[2][2]) * 2.0;
        q = {(m[0][1] + m[1][0]) / s, 0.25 * s, (m[1][2] + m[2][1]) / s,
             (m[2][0] - m[0][2]) / s};
    }
    else
    {
        const double s = std::sqrt(1.0 + m[2][2] - m[0][0] - m[1][1]) * 2.0;
        q = {(m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, 0.25 * s,
             (m[0][1] - m[1][0]) / s};
    }
    return q;
}

void ToRows(const Quat &q, double m[3][3])
{
    m[0][0] = 1.0 - 2.0 * (q.y * q.y + q.z * q.z);
    m[0][1] = 2.0 * (q.x * q.y + q.w * q.z);
    m[0][2] = 2.0 * (q.x * q.z - q.w * q.y);
    m[1][0] = 2.0 * (q.x * q.y - q.w * q.z);
    m[1][1] = 1.0 - 2.0 * (q.x * q.x + q.z * q.z);
    m[1][2] = 2.0 * (q.y * q.z + q.w * q.x);
    m[2][0] = 2.0 * (q.x * q.z + q.w * q.y);
    m[2][1] = 2.0 * (q.y * q.z - q.w * q.x);
    m[2][2] = 1.0 - 2.0 * (q.x * q.x + q.y * q.y);
}

Quat Slerp(const Quat &from, Quat to, double share)
{
    double cosine = from.x * to.x + from.y * to.y + from.z * to.z + from.w * to.w;
    if (cosine < 0.0)
    {
        to = {-to.x, -to.y, -to.z, -to.w};
        cosine = -cosine;
    }
    double a = 1.0 - share;
    double b = share;
    if (cosine < 0.9999995)
    {
        const double angle = std::acos(cosine);
        a = std::sin(a * angle) / std::sin(angle);
        b = std::sin(b * angle) / std::sin(angle);
    }
    Quat q = {from.x * a + to.x * b, from.y * a + to.y * b, from.z * a + to.z * b,
              from.w * a + to.w * b};
    const double length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / length, q.y / length, q.z / length, q.w / length};
}

bool CameraCut(const GRA3DCAMERA &from, const GRA3DCAMERA &to)
{
    double a[3][3];
    double b[3][3];
    double length[3];
    bool mirrored_a;
    bool mirrored_b;

    if (!Split(from.matCoord, a, length, mirrored_a) ||
        !Split(to.matCoord, b, length, mirrored_b) || mirrored_a != mirrored_b)
    {
        return true;
    }
    /* trace(A B^T) = 1 + 2 cos(angle between them) */
    double trace = 0.0;
    for (int i = 0; i < 3; i++)
    {
        for (int j = 0; j < 3; j++)
        {
            trace += a[i][j] * b[i][j];
        }
    }
    return Distance(from.matCoord[3], to.matCoord[3]) > kCutMove ||
           (trace - 1.0) * 0.5 < kCutTurnCos ||
           std::fabs(to.fFov - from.fFov) > kCutZoom * from.fFov;
}

/* A game camera: part of the way from where the last frame left it to where the
 * next will have it.  One that cuts has not cut yet. */
void BlendCamera(const GRA3DCAMERA &from, float share)
{
    GRA3DCAMERA *camera = gra3dGetCamera();

    if (std::memcmp(&from, camera, sizeof(from)) == 0)
    {
        return;
    }
    if (CameraCut(from, *camera))
    {
        *camera = from;
    }
    else
    {
        const GRA3DCAMERA to = *camera;
        MioPan_ForecastBlendMatrix(camera->matCoord, from.matCoord, to.matCoord, share);
        const float ahead = Lerp(Distance(from.vTarget, from.matCoord[3]),
                                 Distance(to.vTarget, to.matCoord[3]), share);
        for (int i = 0; i < 3; i++)
        {
            camera->vTarget[i] = camera->matCoord[3][i] + camera->matCoord[2][i] * ahead;
        }
        camera->vTarget[3] = 1.0f;
        camera->fFov = Lerp(from.fFov, to.fFov, share);
    }
    gra3dApplyCamera(nullptr, 0);
}

void BlendLight(G3DLIGHT &light, const G3DLIGHT &from, float share)
{
    /* One that was off has nowhere to come from. */
    if (light.Type == from.Type && Distance(light.vPosition, from.vPosition) < kCutMove)
    {
        LerpVector(light.vPosition, from.vPosition, light.vPosition, share);
        LerpVector(light.vDirection, from.vDirection, light.vDirection, share);
        const float zero[3] = {0.0f, 0.0f, 0.0f};
        const float length = Distance(light.vDirection, zero);
        if (length > 1e-6f)
        {
            for (int i = 0; i < 3; i++)
            {
                light.vDirection[i] /= length;
            }
        }
    }
}

/* Where somebody who moved from `from` to `to` in the frame is now.  Effects
 * take pos - bpos for a speed, so that is left a whole frame's. */
MOVE_BOX BoxNow(const MOVE_BOX &from, const MOVE_BOX &to, float share)
{
    MOVE_BOX now = to;
    if (Distance(from.pos, to.pos) < kCutMove)
    {
        LerpVector(now.pos, from.pos, to.pos, share);
    }
    for (int i = 0; i < 3; i++)
    {
        now.bpos[i] = now.pos[i] - (to.pos[i] - to.bpos[i]);
    }
    return now;
}

} // namespace

void MioPan_ForecastBlendBox(MOVE_BOX *out, const MOVE_BOX *from, const MOVE_BOX *to,
                             float share)
{
    MOVE_BOX now = BoxNow(*from, *to, share);
    for (int i = 0; i < 3; i++)
    {
        now.rot[i] = Turned(from->rot[i], to->rot[i], share);
    }
    *out = now;
}

extern "C" {

void MioPan_ForecastEnter(void)
{
    g_share = MioPan_StepProgress();
    g_forecasting = true;
}

void MioPan_ForecastLeave(void)
{
    g_forecasting = false;
}

void MioPan_ForecastKeepPose(int slot, ANI_CTRL *ani_ctrl)
{
    Pose &pose = g_poses[slot];
    HeaderSection *hs = ani_ctrl->base_p;
    SGDCOORDINATE *cp = hs->coordp;
    const int bones = (int)hs->blocks - 1;

    pose.bones.resize((size_t)bones * 16);
    for (int i = 0; i < bones; i++)
    {
        std::memcpy(&pose.bones[(size_t)i * 16], cp[i].matCoord, sizeof(cp[i].matCoord));
    }
    MOT_VERTICES runs[MOT_VERTICES_MAX];
    const int num = motListVertices(ani_ctrl, runs);
    pose.vertices.clear();
    for (int run = 0; run < num; run++)
    {
        const float *v = runs[run].v[0];
        pose.vertices.insert(pose.vertices.end(), v, v + (size_t)runs[run].count * 4);
    }
}

void MioPan_ForecastBlendPose(int slot, ANI_CTRL *ani_ctrl, float share)
{
    const Pose &pose = g_poses[slot];
    HeaderSection *hs = ani_ctrl->base_p;
    SGDCOORDINATE *cp = hs->coordp;
    const size_t bones = hs->blocks - 1;

    if (pose.bones.size() != bones * 16 || Distance(&pose.bones[12], cp->matCoord[3]) >= kCutMove)
    {
        return;
    }
    for (size_t i = 0; i < bones; i++)
    {
        float from[4][4];
        std::memcpy(from, &pose.bones[i * 16], sizeof(from));
        MioPan_ForecastBlendMatrix(cp[i].matCoord, from, cp[i].matCoord, share);
    }
    sgdCalcBoneCoordinate(cp, (int)bones);

    /* In the space of the bone it hangs from, so it goes with the body. */
    MOT_VERTICES runs[MOT_VERTICES_MAX];
    const int num = motListVertices(ani_ctrl, runs);
    size_t at = 0;
    for (int run = 0; run < num; run++)
    {
        if (at + (size_t)runs[run].count * 4 > pose.vertices.size())
        {
            break;
        }
        for (int i = 0; i < runs[run].count; i++, at += 4)
        {
            LerpVector(runs[run].v[i], &pose.vertices[at], runs[run].v[i], share);
        }
    }
}

int MioPan_Forecasting(void)
{
    return g_forecasting ? 1 : 0;
}

float MioPan_ForecastShare(void)
{
    return g_forecasting ? g_share : 1.0f;
}

float MioPan_ForecastKeep(float keep)
{
    return g_forecasting ? 1.0f - (1.0f - keep) * g_share : keep;
}

void MioPan_ForecastTurn(float *angle, float from)
{
    if (g_forecasting)
    {
        *angle = Turned(from, *angle, g_share);
    }
}

void MioPan_ForecastBlendMatrix(float (*out)[4], const float (*from)[4],
                                const float (*to)[4], float share)
{
    double a[3][3];
    double b[3][3];
    double length_a[3];
    double length_b[3];
    bool mirrored_a;
    bool mirrored_b;
    float result[4][4];

    for (int i = 0; i < 4; i++)
    {
        for (int j = 0; j < 4; j++)
        {
            result[i][j] = Lerp(from[i][j], to[i][j], share);
        }
    }
    if (Split(from, a, length_a, mirrored_a) && Split(to, b, length_b, mirrored_b) &&
        mirrored_a == mirrored_b)
    {
        double rows[3][3];
        ToRows(Slerp(FromRows(a), FromRows(b), share), rows);
        for (int i = 0; i < 3; i++)
        {
            double length = length_a[i] + (length_b[i] - length_a[i]) * share;
            length = i == 0 && mirrored_a ? -length : length;
            for (int j = 0; j < 3; j++)
            {
                result[i][j] = (float)(rows[i][j] * length);
            }
        }
    }
    std::memcpy(out, result, sizeof(result));
}

void MioPan_ForecastRun(int during)
{
    PLCMN_WRK &mio = plyr_wrk.cmn_wrk;
    MOVE_BOX &box = mio.mbox;
    const GRA3DCAMERA camera = *gra3dGetCamera();
    const G3DLIGHT torch = plyr_wrk.fl;
    const G3DLIGHT bounce = plyr_wrk.reflectionlight;

    if (during == MIOPAN_FORECAST_SCENE)
    {
        g_camera_moved = true;
        return;
    }

    /* The debug cameras are flown by the pad on whole frames. */
    if (DebugCameraMenu.FreeCameraON != 0 || DebugCameraMenu.CameraDebugON != 0)
    {
        return;
    }

    g_share = MioPan_StepProgress();
    g_forecasting = true;
    const float share = g_share;

    /* The frame's own order: her pose from where she stands, then the step she
     * takes, then the camera. */
    const bool posed = PlyrForecastPose() != 0;
    const MOVE_BOX mayu_from = sis_wrk.cmn_wrk.mbox;
    const MOVE_BOX from = box;
    const float from_pitch = plyr_wrk.frot_x;
    const PROOM_INFO room = mio.pr_info;

    switch (during)
    {
    case MIOPAN_FORECAST_PLAY:
        PlyrForecastMove(1);
        break;
    case MIOPAN_FORECAST_MESSAGE:
    case MIOPAN_FORECAST_DAMAGE:
        PlyrForecastMove(0);
        break;
    case MIOPAN_FORECAST_DOOR:
        PlyrForecastMove(GetPlyrDoorMoveFlg() != 0 ? 0 : -1);
        break;
    default:
        PlyrForecastMove(-1);
        break;
    }
    if (during != MIOPAN_FORECAST_GHOST_DIES)
    {
        SisterForecastMove();   /* may push Mio back out of her */
    }

    const MOVE_BOX next = box;
    const bool finder = mio.mode == kModeFinder;
    const bool eyes = FirstPersonViewActive() != 0;
    const bool shoulder = ThirdPersonViewActive() != 0;

    const MOVE_BOX now = BoxNow(from, next, share);

    if (finder || eyes)
    {
        /* These place the eye on her and turn by a share themselves. */
        box = now;
        CameraMain();
        if (finder && !CameraCut(camera, *gra3dGetCamera()))
        {
            gra3dGetCamera()->fFov = Lerp(camera.fFov, gra3dGetCamera()->fFov, share);
            gra3dApplyCamera(nullptr, 1);
        }
    }
    else
    {
        CameraMain();
        if (!shoulder || ThirdPersonViewActive() == 0)
        {
            BlendCamera(camera, share);
        }
        const float yaw = Turned(from.rot[1], box.rot[1], share);
        plyr_wrk.frot_x = Turned(from_pitch, plyr_wrk.frot_x, share);
        box = now;
        box.rot[1] = yaw;
    }

    if (SisterForecastPose() != 0)
    {
        SisterForecastPoseBlend(share);
    }
    MioPan_ForecastBlendBox(&sis_wrk.cmn_wrk.mbox, &mayu_from, &sis_wrk.cmn_wrk.mbox, share);

    const bool held = during == MIOPAN_FORECAST_MESSAGE || during == MIOPAN_FORECAST_READING ||
                      during == MIOPAN_FORECAST_DOOR;
    EnemyForecastMove(share, !held, during != MIOPAN_FORECAST_DOOR);
    FlyForecastMove(share, !held);

    /* She is in the next room when the game has prepared for it. */
    mio.pr_info = room;

    if (posed)
    {
        PlyrForecastPoseBlend(share);
    }
    if (eyes && !finder)
    {
        PlyrFlashlight(0);      /* along the view, as it is now */
    }
    else
    {
        BlendLight(plyr_wrk.fl, torch, share);
        BlendLight(plyr_wrk.reflectionlight, bounce, share);
    }

    g_forecasting = false;
    g_camera_moved = true;
}

void MioPan_ForecastSettle(void)
{
    if (g_camera_moved)
    {
        g_camera_moved = false;

        /* Applying squares the record up again, which need not come out the
         * same to the last bit. */
        const GRA3DCAMERA camera = *gra3dGetCamera();
        gra3dApplyCamera(nullptr, 0);
        *gra3dGetCamera() = camera;
    }
}

} // extern "C"
