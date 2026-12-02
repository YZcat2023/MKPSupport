// MKPSupport Orca: 原生校准图形（XY 笔尖偏移 / Z 涂胶高度）。
//
// 老版 MKP 的校准是一段硬编码：切片完再回头扫描切片结果里的
// "Precise Calibration" / "ZOffset Calibration" 注释，然后往 G-code 尾巴里插几条固定坐标的线。
// 这里改成切片器自己在切片末尾按参数生成：参数由校准对话框写入，只用于这一次切片，
// 不进入打印预设，也不塞进 PrintConfig。
//
//   XY: 横竖各 N 条短线。第 i 条相对标称位置偏移 (i-(N-1)/2)*step，横线偏 Y、纵线偏 X。
//       笔尖实际落在第几条，就是笔尖在那一轴上的偏差，差值写回 glue_offset_x / glue_offset_y。
//   Z : N 个涂胶栅格，每个比上一个低 z_step，每画完一个停 dwell 秒。用户看到涂胶正好压住
//       纸面就停，那一个平面的高度就是笔尖该有的 Z。

#pragma once

#include <string>

namespace Slic3r {

enum class MkpCalibMode { None = 0, XY, Z };

struct MkpCalibParams {
    MkpCalibMode mode = MkpCalibMode::None;

    int    count       = 11;     // 条数 / 平面数
    double x_step      = 0.2;    // 纵线 X 偏移步进 (mm)
    double y_step      = 0.2;    // 横线 Y 偏移步进 (mm)
    double z_step      = 0.1;    // Z 每级递降 (mm)

    double line_pitch  = 4.0;    // XY 相邻线间距 (mm)
    double line_length = 30.0;   // XY 线长（老版 20 mm 太短，笔尖一歪就整条甩出纸外） (mm)

    // 校准纸上各个图形的原点 = 纸左下角（sheet_x/sheet_y）+ 固定内偏移。
    // 老版把纸放在 256 床中心，纸左下角就是 (101.227, 100.910) / (59.890, 110.991)，
    // 所以下面这两个默认值配上内偏移，和老版绝对坐标逐位一致；换了床只挪纸，偏移不变。
    double sheet_x     = 101.227; // XY 校准纸左下角 X（世界坐标）
    double sheet_y     = 100.910; // XY 校准纸左下角 Y
    double z_sheet_x   = 59.890;  // Z 校准纸左下角 X
    double z_sheet_y   = 110.991; // Z 校准纸左下角 Y

    // Z 平面以当前笔尖贴床高度 (env.z_base) 为中心上下摊开：第 i 块（0 起）比贴床高
    // (half - i) * z_step，half = (count-1)/2。中间的平面正好贴床，相邻两块差一个步进，
    // 步进调多大都不会把整排顶到一侧去。
    double z_pitch     = 11.0;   // Z 平面之间的 X 间距 (mm)
    double patch_size  = 10.0;   // Z 栅格边长 (mm)
    double patch_pitch = 0.377;  // Z 排线垂直间距 (mm)：照老版 calibe.py 的 ZOffset 宏实测 (0.533/√2)
    double dwell       = 10.0;   // 每块画完停多少秒 (s)

    bool   music       = true;   // 开始前播放提示音
};

// 机器/笔的一次性条件，由 GCode 从当前预设填好再交进来。
struct MkpCalibEnv {
    double z_base     = 0.;      // 笔尖贴床的 Z（首层高 + z 偏移 + 笔 Z 偏移）
    double lift       = 2.0;     // 抬笔高度
    double offset_x   = 0.;      // 笔尖相对喷嘴的已知 X 补偿（画线时要补上）
    double offset_y   = 0.;      // 笔尖相对喷嘴的已知 Y 补偿
    double travel_f   = 6000.;   // 空走进给 mm/min
    double draw_f     = 1200.;   // 画线进给 mm/min
    int    decimals   = 3;
    std::string grab_gcode;      // 放笔宏
    std::string release_gcode;   // 收笔宏
    std::string music_gcode;     // 唱歌宏（可为空）
};

// 当前生效的校准参数。对话框点"开始切片"前写入，导出侧取走一次就清空（一次性票据）。
const MkpCalibParams &mkp_calib_params();
void set_mkp_calib_params(const MkpCalibParams &params);
// 加锁取一份拷贝，导出线程用这个（参数由对话框在切片结束/关窗时清空）。
MkpCalibParams mkp_calib_params_copy();

// 生成校准 G-code；mode 为 None 时返回空串。
std::string mkp_calib_gcode(const MkpCalibParams &params, const MkpCalibEnv &env);

// 这一次导出到底有没有真的写出校准块，给对话框判断切片成功用。
void mark_mkp_calib_emitted();
void clear_mkp_calib_emitted();
bool mkp_calib_emitted();

} // namespace Slic3r
