#ifndef slic3r_MkpCalibDialog_hpp_
#define slic3r_MkpCalibDialog_hpp_

#include <wx/dialog.h>
#include <wx/timer.h>

#include <libslic3r/MkpCalib.hpp>
#include <libslic3r/Point.hpp>

#include <string>
#include <vector>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r {
namespace GUI {

class Plater;

// MKPSupport Orca: XY / Z 校准窗口。
//
// 窗口里没有一行原生控件——整个界面就是 resources/web/mkp_calib 那一页（从 MKPSpectrum
// 的校准向导搬过来的），它自己有两页，两页共享顶栏和左侧盘面，只换右侧面板：
//   第 1 页：左侧是静态、不可选中的盘面预览；右侧是 X / Y（或 Z）步进输入 + 说明，
//            底部是蓝色"开始切片 →"和 ▼（切完变"打印"，▼ 里是打印 / 导出）。
//   第 2 页：常规操作页——左侧盘面可点选线/平面，右侧是读数 + 1/2/3 说明，底部打印 / 返回 / 保存。
// 原生这边只做四件事：装校准纸、锁盘、把步进交给切片器并触发工具栏切片、把结果写回工艺预设。
class MkpCalibDialog : public wxDialog
{
public:
    enum class Kind { XY, Z };

    MkpCalibDialog(wxWindow *parent, Plater *plater, Kind kind);
    ~MkpCalibDialog() override;

private:
    void create_page();
    void load_calibration_model();
    void capture_sheet_origin(size_t first_new_object);
    bool measure_sheet_origin(const std::vector<std::string> &names);
    void lock_plate();
    void unlock_plate();

    void on_page_loaded(wxWebViewEvent &evt);
    void on_page_message(wxWebViewEvent &evt);
    void start_slice(double step_x, double step_y, double step_z, int count);
    void on_timer(wxTimerEvent &evt);
    void send_toolbar_event(bool print);
    void restore_wall_generator();
    void apply_values(double x, double y, double z);
    void run_script(const wxString &script);

    static std::string values_path();
    static void        write_saved_values(const std::string &values);

    Plater        *m_plater{ nullptr };
    Kind           m_kind{ Kind::XY };
    wxWebView     *m_page{ nullptr };
    wxTimer        m_timer;
    bool           m_waiting{ false };
    bool           m_seen_running{ false };
    int            m_wait_ticks{ 0 };
    MkpCalibParams m_last_params;
    Vec2d          m_sheet_min{ 0., 0. };
    std::vector<std::string> m_sheet_names;
    bool           m_have_sheet{ false };
    std::string    m_prev_wall_generator;
    bool           m_wall_restore{ false };
    bool           m_plate_locked_by_us{ false };
    bool           m_prev_plate_locked{ false };
    int            m_locked_plate_index{ -1 };
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_MkpCalibDialog_hpp_
