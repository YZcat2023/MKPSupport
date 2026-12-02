#include "MkpCalib.hpp"

#include <algorithm>
#include <atomic>
#include <utility>
#include <cmath>
#include <cstdio>
#include <mutex>

namespace Slic3r {

namespace {

MkpCalibParams       g_params;
std::mutex           g_params_mutex;
std::atomic<bool>    g_emitted{false};

std::string xy(double x, double y, double z, double f, int decimals, const char *comment)
{
    char buf[192];
    char xs[32], ys[32], zs[32];
    snprintf(xs, sizeof(xs), "%.*f", decimals, x);
    snprintf(ys, sizeof(ys), "%.*f", decimals, y);
    snprintf(zs, sizeof(zs), "%.*f", decimals, z);
    if (f > 0.)
        snprintf(buf, sizeof(buf), "G1 X%s Y%s Z%s F%.0f", xs, ys, zs, f);
    else
        snprintf(buf, sizeof(buf), "G1 X%s Y%s Z%s", xs, ys, zs);
    std::string out(buf);
    if (comment != nullptr && *comment != '\0') {
        out += " ; ";
        out += comment;
    }
    out += "\n";
    return out;
}

// 外部片段（唱歌 / 放笔 / 收笔宏）不一定以换行结尾，直接拼会把下一条 G-code 粘到注释后面，
// 统一走这里保证块与块之间一定换行。
void append_block(std::string &out, const std::string &block)
{
    if (block.empty())
        return;
    out += block;
    if (out.back() != '\n')
        out += '\n';
}

// XY：横线测 Y 偏移，纵线测 X 偏移，两组线在校准纸上排成 L 形，各自 count 条 line_pitch 间距。
// 笔尖相对喷嘴有 (offset_x, offset_y) 的固定偏移，命令坐标必须先补上这个已知量：
// 老版就是这么做的（nominal + 当前偏移 + 第 i 条试验值），这样"第几条正好重合"读出来的
// 才是相对当前偏移的增量，而不是一个绝对值。
std::string xy_gcode(const MkpCalibParams &p, const MkpCalibEnv &env)
{
    std::string gcode;
    const int    count = std::max(2, p.count);
    const double half  = 0.5 * double(count - 1);
    const double z_pen = env.z_base;
    const double z_lift = env.z_base + std::max(0., env.lift);
    const double len   = std::max(1., p.line_length);
    const double pitch = std::max(0.2, p.line_pitch);
    const double ox    = env.offset_x;
    const double oy    = env.offset_y;

    // 相对校准纸的固定内偏移，按纸面实测的印线中心反算（= 104.530 / 114.840 /
    // 114.523 / 104.830 四个绝对坐标减纸左下角 101.227 / 100.910）。四个数一个都不能凭印象取：
    // 横线基准 Y 取错 2 mm（老的 X1/P1 变体是 112.830），画出来的线就整体压在两条印线中间。
    const double hx0 = p.sheet_x + 3.303 + ox;   // 横线起点 X  = 104.530
    const double hy0 = p.sheet_y + 13.930 + oy;  // 横线基准 Y  = 114.840（印线中心 114.840）
    const double vx0 = p.sheet_x + 13.296 + ox;  // 纵线基准 X  = 114.523
    const double vy0 = p.sheet_y + 3.920 + oy;   // 纵线起点 Y  = 104.830

    gcode += "; MKPSUPPORT_CALIB_BEGIN xy\n";
    if (p.music)
        append_block(gcode, env.music_gcode);
    gcode += "G90\n";
    append_block(gcode, env.grab_gcode);

    // 横线：笔沿 +X 画，每条的 Y 偏 (i-half)*y_step。Y 偏移错了，墨迹会落到别的条上。
    for (int i = 0; i < count; ++i) {
        const double dy = (double(i) - half) * p.y_step;
        const double y  = hy0 + double(i) * pitch + dy;
        gcode += xy(hx0, y, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB travel");
        gcode += xy(hx0, y, z_pen, env.draw_f, env.decimals, "MKPSUPPORT_CALIB down");
        gcode += xy(hx0 + len, y, z_pen, env.draw_f, env.decimals, "MKPSUPPORT_CALIB line");
        gcode += xy(hx0 + len, y, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB up");
    }

    // 纵线：并排右移一组，笔沿 +Y 画，每条的 X 偏 (i-half)*x_step。
    for (int i = 0; i < count; ++i) {
        const double dx = (double(i) - half) * p.x_step;
        const double x  = vx0 + double(i) * pitch + dx;
        gcode += xy(x, vy0, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB travel");
        gcode += xy(x, vy0, z_pen, env.draw_f, env.decimals, "MKPSUPPORT_CALIB down");
        gcode += xy(x, vy0 + len, z_pen, env.draw_f, env.decimals, "MKPSUPPORT_CALIB line");
        gcode += xy(x, vy0 + len, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB up");
    }

    gcode += xy(hx0, hy0, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB park");
    append_block(gcode, env.release_gcode);
    gcode += "; MKPSUPPORT_CALIB_END xy\n";
    return gcode;
}

// Z：一排涂胶栅格，第 i 块比第 i-1 块低 z_step，画完停 dwell 秒等人看胶量。
std::string z_gcode(const MkpCalibParams &p, const MkpCalibEnv &env)
{
    std::string gcode;
    const int    count  = std::max(2, p.count);
    const double half   = 0.5 * double(count - 1);
    const double size   = std::max(1., p.patch_size);
    const double pitch  = std::max(0.05, p.patch_pitch);
    // Z 排线用 Z 校准纸自己的左下角 + 固定内偏移，对齐纸面 11 个方块的左下角：
    // 方块 k 占 [67.921+11k, 77.921+11k] x [125.891, 135.891]，排线 10x10 正好铺满，不压到方块外的边框。
    const double x0     = p.z_sheet_x + 8.031 + env.offset_x;
    const double y0     = p.z_sheet_y + 14.900 + env.offset_y;

    // 排线画法照抄老版 ZOffset 片段：45° 斜线（x+y=常数）边到边来回走，全程不抬笔。
    // 斜线沿 (x+y) 的步进 = 垂直间距 * √2；线数按方块对角线均分，首尾各留半格。
    const double diag     = 2.0 * size;                       // x+y 的跨度
    const double t_step   = pitch * std::sqrt(2.0);
    const int    strokes  = std::max(2, int(std::lround(diag / t_step)) - 1);
    const double t_pitch  = diag / double(strokes + 1);

    gcode += "; MKPSUPPORT_CALIB_BEGIN z\n";
    if (p.music)
        append_block(gcode, env.music_gcode);
    gcode += "G90\n";
    append_block(gcode, env.grab_gcode);

    for (int i = 0; i < count; ++i) {
        const double bx = x0 + double(i) * p.z_pitch;
        const double z  = env.z_base + (half - double(i)) * p.z_step;
        const double z_lift = z + std::max(0., env.lift);
        double cur_x = bx, cur_y = y0;
        gcode += xy(cur_x, cur_y, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB travel");
        gcode += xy(cur_x, cur_y, z, env.draw_f, env.decimals, "MKPSUPPORT_CALIB down");
        for (int k = 1; k <= strokes; ++k) {
            const double t = double(k) * t_pitch;
            // 斜线两端：t<=size 时贴左/下边，t>size 时贴上/右边。
            double ax, ay, bxx, byy;
            if (t <= size) { ax = t; ay = 0.; bxx = 0.; byy = t; }
            else           { ax = t - size; ay = size; bxx = size; byy = t - size; }
            if ((k % 2) == 0) { std::swap(ax, bxx); std::swap(ay, byy); }
            // 段与段之间沿边平移，笔不离纸，正好接上下一刀。
            cur_x = bx + ax; cur_y = y0 + ay;
            gcode += xy(cur_x, cur_y, z, env.draw_f, env.decimals, "MKPSUPPORT_CALIB step");
            cur_x = bx + bxx; cur_y = y0 + byy;
            gcode += xy(cur_x, cur_y, z, env.draw_f, env.decimals, "MKPSUPPORT_CALIB hatch");
        }
        // 原地抬笔，再离开这一块：抬升和横移分成两条，避免斜着从纸面上刮过去。
        gcode += xy(cur_x, cur_y, z_lift, env.travel_f, env.decimals, "MKPSUPPORT_CALIB up");
        if (p.dwell > 0.) {
            // 老版用 G4 P<毫秒>，Bambu 与 Klipper 都认，这里保持一致。
            char buf[96];
            snprintf(buf, sizeof(buf), "G4 P%d ; MKPSUPPORT_CALIB dwell %d\n", int(std::lround(p.dwell * 1000.)), i + 1);
            gcode += buf;
        }
    }

    append_block(gcode, env.release_gcode);
    gcode += "; MKPSUPPORT_CALIB_END z\n";
    return gcode;
}

} // namespace

const MkpCalibParams &mkp_calib_params()
{
    return g_params;
}

void mark_mkp_calib_emitted()
{
    g_emitted.store(true);
}

void clear_mkp_calib_emitted()
{
    g_emitted.store(false);
}

bool mkp_calib_emitted()
{
    return g_emitted.load();
}

void set_mkp_calib_params(const MkpCalibParams &params)
{
    std::lock_guard<std::mutex> lock(g_params_mutex);
    g_params = params;
}

MkpCalibParams mkp_calib_params_copy()
{
    std::lock_guard<std::mutex> lock(g_params_mutex);
    return g_params;
}

std::string mkp_calib_gcode(const MkpCalibParams &params, const MkpCalibEnv &env)
{
    switch (params.mode) {
    case MkpCalibMode::XY: return xy_gcode(params, env);
    case MkpCalibMode::Z:  return z_gcode(params, env);
    default:               return std::string();
    }
}

} // namespace Slic3r
