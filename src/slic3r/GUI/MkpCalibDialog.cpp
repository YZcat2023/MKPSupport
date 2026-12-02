#include "MkpCalibDialog.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/BackgroundSlicingProcess.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"

#include <libslic3r/MkpCalib.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/BoundingBox.hpp>
#include <libslic3r/Preset.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/Utils.hpp>
#include <libslic3r/Format/ProjectStrategy.hpp>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <wx/display.h>
#include <wx/sizer.h>
#include <wx/webview.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI {

namespace {

using json = nlohmann::json;

// 同一次运行里同一张校准纸只放一次：对话框可能被反复打开，重复 load_files 会在床上
// 叠出第二、第三张纸。放好之后只记"哪几个对象是这张纸"，每次切片前按它们此刻的
// 位置重新量左下角——用户把纸挪到别处，排线就跟着纸走。
std::vector<std::string> g_xy_sheet_names;
std::vector<std::string> g_z_sheet_names;

const DynamicPrintConfig *edited_print_config()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle == nullptr ? nullptr : &bundle->prints.get_edited_preset().config;
}

double preset_float(const char *key)
{
    const DynamicPrintConfig *cfg = edited_print_config();
    return (cfg != nullptr && cfg->has(key)) ? cfg->opt_float(key) : 0.;
}

bool apply_to_print_preset(const std::vector<std::pair<std::string, std::string>> &settings, std::string &error)
{
    Tab *tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    if (tab == nullptr) {
        error = "process tab is not available";
        return false;
    }
    try {
        tab->apply_preset_config_values(settings);
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
    return true;
}

} // namespace

MkpCalibDialog::MkpCalibDialog(wxWindow *parent, Plater *plater, Kind kind)
    : wxDialog(parent, wxID_ANY, kind == Kind::Z ? _L("Z 校准") : _L("XY 校准"),
               wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
      m_plater(plater), m_kind(kind), m_timer(this)
{
    load_calibration_model();
    lock_plate();
    create_page();

    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &evt) {
        if (evt.GetKeyCode() == WXK_ESCAPE) {
            Close();
            return;
        }
        evt.Skip();
    });
    // 关窗就把这次校准的参数一并撤回，免得留在库里被下一次普通切片带上。
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) {
        m_timer.Stop();
        m_waiting = false;
        set_mkp_calib_params(MkpCalibParams{});
        restore_wall_generator();
        unlock_plate();
        Destroy();
    });
    Bind(wxEVT_TIMER, &MkpCalibDialog::on_timer, this);
}

MkpCalibDialog::~MkpCalibDialog() = default;

// 整页就是那一页网页；原生这边不留标题、不留按钮，窗口只负责装模型和切片。
void MkpCalibDialog::create_page()
{
    const boost::filesystem::path page =
        boost::filesystem::path(resources_dir()) / "web" / "mkp_calib" / "index.html";
    if (!boost::filesystem::exists(page)) {
        BOOST_LOG_TRIVIAL(error) << "MkpCalibDialog: calibration page missing: " << page.string();
        return;
    }

    m_page = WebView::CreateWebView(this, "");
    if (m_page == nullptr) {
        BOOST_LOG_TRIVIAL(error) << "MkpCalibDialog: could not create the calibration web view";
        return;
    }
    m_page->Bind(wxEVT_WEBVIEW_LOADED, &MkpCalibDialog::on_page_loaded, this);
    m_page->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &MkpCalibDialog::on_page_message, this);

    MkpCalibParams def;
    wxString url = file_url_from_path(page);
    url += wxString::Format(
        "?kind=%s&stepx=%.4f&stepy=%.4f&stepz=%.4f&count=%d&x=%.3f&y=%.3f&z=%.3f",
        (m_kind == Kind::XY ? "xy" : "z"), def.x_step, def.y_step, def.z_step, def.count,
        preset_float("glue_offset_x"), preset_float("glue_offset_y"), preset_float("glue_offset_z"));

    auto *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(m_page, 1, wxEXPAND);
    SetSizer(sizer);

    // 抄来的那一页要同时放得下盘面 + 读数 + 1/2/3 说明，尺寸按屏幕可用区给。
    const int    display = wxDisplay::GetFromWindow(this);
    const wxRect area    = wxDisplay(display == wxNOT_FOUND ? 0 : display).GetClientArea();
    // 整页布局是左列固定、右列切换，816x516（原 1360x860 的 60%）正好放得下。
    SetSize(wxSize(std::min(area.GetWidth() - FromDIP(40), FromDIP(816)),
                   std::min(area.GetHeight() - FromDIP(60), FromDIP(516))));
    CentreOnParent();

    m_page->LoadURL(url);
}

void MkpCalibDialog::run_script(const wxString &script)
{
    if (m_page != nullptr)
        WebView::RunScript(m_page, script);
}

void MkpCalibDialog::on_page_loaded(wxWebViewEvent &evt)
{
    evt.Skip();
    // 页面自己从 query 里取了"现在"的偏移，这里再推一次，保证和预设逐位一致。
    run_script(wxString::Format(
        "window.mkpCalib && window.mkpCalib.setSaved({x:%.3f,y:%.3f,z:%.3f});",
        preset_float("glue_offset_x"), preset_float("glue_offset_y"), preset_float("glue_offset_z")));
}

void MkpCalibDialog::on_page_message(wxWebViewEvent &evt)
{
    json msg = json::parse(evt.GetString().ToStdString(), nullptr, false);
    if (msg.is_discarded() || !msg.is_object() || msg.value("mkp", std::string()) != "calib")
        return;

    const json values = msg.contains("values") && msg["values"].is_object() ? msg["values"] : json::object();
    const auto num = [](const json &src, const char *key, double fallback) {
        if (!src.contains(key) || !src[key].is_number())
            return fallback;
        const double v = src[key].get<double>();
        return std::isfinite(v) ? v : fallback;
    };

    const std::string action = msg.value("action", std::string());
    if (action == "slice") {
        const json steps = msg.contains("steps") && msg["steps"].is_object() ? msg["steps"] : json::object();
        MkpCalibParams def;
        start_slice(num(steps, "x", def.x_step), num(steps, "y", def.y_step),
                    num(steps, "z", def.z_step), int(num(msg, "count", def.count)));
    } else if (action == "print") {
        send_toolbar_event(true);
    } else if (action == "export") {
        send_toolbar_event(false);
    } else if (action == "apply") {
        apply_values(num(values, "x", preset_float("glue_offset_x")),
                     num(values, "y", preset_float("glue_offset_y")),
                     num(values, "z", preset_float("glue_offset_z")));
    } else if (action == "back") {
        // 返回第一页改步进：这次的切片结果作废，参数先撤掉。
        m_waiting = false;
        m_timer.Stop();
    } else if (action == "close") {
        Close();
    }
}

void MkpCalibDialog::load_calibration_model()
{
    if (m_plater == nullptr)
        return;
    std::vector<std::string> &names = (m_kind == Kind::Z) ? g_z_sheet_names : g_xy_sheet_names;
    if (!names.empty() && measure_sheet_origin(names)) {
        m_sheet_names = names;
        return;
    }
    names.clear();
    m_sheet_names.clear();

    const boost::filesystem::path model = boost::filesystem::path(resources_dir()) / "calib" / "mkp" /
        (m_kind == Kind::Z ? "ZOffset_Calibration.3mf" : "Precise_Calibration.3mf");
    if (!boost::filesystem::exists(model)) {
        BOOST_LOG_TRIVIAL(warning) << "MkpCalibDialog: calibration sheet missing: " << model.string();
        return;
    }
    const size_t before = m_plater->model().objects.size();
    m_plater->load_files({ model }, LoadStrategy::LoadModel);
    capture_sheet_origin(before);
    if (m_have_sheet)
        names = m_sheet_names;
}

void MkpCalibDialog::capture_sheet_origin(size_t first_new_object)
{
    if (m_plater == nullptr)
        return;
    const Model &model = m_plater->model();
    m_sheet_names.clear();
    for (size_t o = first_new_object; o < model.objects.size(); ++o) {
        const ModelObject *object = model.objects[o];
        if (object != nullptr && !object->name.empty())
            m_sheet_names.push_back(object->name);
    }
    measure_sheet_origin(m_sheet_names);
}

bool MkpCalibDialog::measure_sheet_origin(const std::vector<std::string> &names)
{
    m_have_sheet = false;
    if (m_plater == nullptr || names.empty())
        return false;

    const Model &model = m_plater->model();
    PartPlateList &plates = m_plater->get_partplate_list();
    PartPlate     *plate  = plates.get_plate(plates.get_curr_plate_index());

    auto is_sheet = [&names](const ModelObject *object) {
        return object != nullptr && !object->name.empty() &&
               std::find(names.begin(), names.end(), object->name) != names.end();
    };

    BoundingBoxf3 box;
    BoundingBoxf3 fallback;
    for (size_t o = 0; o < model.objects.size(); ++o) {
        const ModelObject *object = model.objects[o];
        if (!is_sheet(object))
            continue;
        for (size_t i = 0; i < object->instances.size(); ++i) {
            const BoundingBoxf3 instance_box = object->instance_bounding_box(i);
            fallback.merge(instance_box);
            if (plate != nullptr && !plate->contain_instance(int(o), int(i)))
                continue;
            box.merge(instance_box);
        }
    }
    if (!box.defined)
        box = fallback;
    if (!box.defined)
        return false;

    Vec2d plate_origin(0., 0.);
    if (plate != nullptr) {
        const Vec3d origin = plate->get_origin();
        plate_origin = Vec2d(origin.x(), origin.y());
    }
    m_sheet_min  = Vec2d(box.min.x(), box.min.y()) - plate_origin;
    m_have_sheet = true;
    return true;
}

void MkpCalibDialog::lock_plate()
{
    if (m_plater == nullptr)
        return;
    PartPlateList &plates = m_plater->get_partplate_list();
    const int      index  = plates.get_curr_plate_index();
    m_locked_plate_index = index;
    if (PartPlate *plate = plates.get_plate(index); plate != nullptr) {
        m_prev_plate_locked  = plate->is_locked();
        m_plate_locked_by_us = !m_prev_plate_locked;
    }
    plates.lock_plate(index, true);
    m_plater->set_current_canvas_as_dirty();
}

void MkpCalibDialog::unlock_plate()
{
    if (m_plater == nullptr || !m_plate_locked_by_us)
        return;
    m_plate_locked_by_us = false;
    PartPlateList &plates = m_plater->get_partplate_list();
    const int index = m_locked_plate_index >= 0 ? m_locked_plate_index : plates.get_curr_plate_index();
    plates.lock_plate(index, m_prev_plate_locked);
    m_plater->set_current_canvas_as_dirty();
}

void MkpCalibDialog::start_slice(double step_x, double step_y, double step_z, int count)
{
    if (m_plater == nullptr)
        return;

    MkpCalibParams params;
    params.mode = (m_kind == Kind::XY) ? MkpCalibMode::XY : MkpCalibMode::Z;
    params.count = std::max(2, std::min(41, count));
    if (m_kind == Kind::XY) {
        params.x_step = std::clamp(step_x, 0.01, 5.0);
        params.y_step = std::clamp(step_y, 0.01, 5.0);
    } else {
        params.z_step = std::clamp(step_z, 0.01, 5.0);
    }

    // 对话框开着的时候用户可能已经把校准纸挪了位置：切片前按它此刻的实际包围盒重算一次。
    if (!measure_sheet_origin(m_sheet_names))
        BOOST_LOG_TRIVIAL(warning) << "MkpCalibDialog: calibration sheet not found while slicing";
    if (m_have_sheet) {
        params.sheet_x   = m_sheet_min.x();
        params.sheet_y   = m_sheet_min.y();
        params.z_sheet_x = m_sheet_min.x();
        params.z_sheet_y = m_sheet_min.y();
    }
    m_last_params = params;
    set_mkp_calib_params(params);
    clear_mkp_calib_emitted();

    // XY 校准时墙生成器统一切成 Arachne：校准线太细，经典生成器会把它当成一条孤立外壁。
    if (m_kind == Kind::XY) {
        const DynamicPrintConfig *cfg = edited_print_config();
        if (!m_wall_restore)
            m_prev_wall_generator = (cfg != nullptr && cfg->has("wall_generator"))
                ? cfg->opt_serialize("wall_generator") : std::string();
        m_wall_restore = false;
        std::string error;
        std::vector<std::pair<std::string, std::string>> settings;
        settings.emplace_back("wall_generator",
            ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Arachne).serialize());
        if (apply_to_print_preset(settings, error))
            m_wall_restore = true;
        else
            BOOST_LOG_TRIVIAL(error) << "MkpCalibDialog: could not switch wall generator: " << error;
    }

    // 上一刀切成功后，Print 处于 finished 状态；reslice() 里的 FORCE_RESTART 只在 Print 尚未
    // finished 时才真正重启，所以"返回上一步再切一次"会一直等不到新的校准线。先把这份已完成的
    // Print 作废（reset 内部 invalidate_all_steps），让下一次 reslice 必定真正重切。
    BackgroundSlicingProcess &bp = m_plater->background_process();
    if (bp.finished())
        bp.reset();

    wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));

    m_waiting      = true;
    m_seen_running = false;
    m_wait_ticks   = 0;
    m_timer.Start(300);
}

void MkpCalibDialog::on_timer(wxTimerEvent &)
{
    if (!m_waiting)
        return;
    ++m_wait_ticks;

    const bool running = m_plater != nullptr && m_plater->is_background_process_slicing();
    if (running) {
        m_seen_running = true;
        return;
    }
    // 后台切片是排队启动的：没看到它跑起来之前先给足启动余量。
    if (!m_seen_running && !mkp_calib_emitted() && m_wait_ticks < 40)
        return;

    m_timer.Stop();
    m_waiting = false;

    if (!mkp_calib_emitted()) {
        run_script("window.mkpCalib && window.mkpCalib.onSliceFailed();");
        return;
    }

    run_script(wxString::Format(
        "window.mkpCalib && window.mkpCalib.onSliced({x:%.4f,y:%.4f,z:%.4f});",
        m_last_params.x_step, m_last_params.y_step, m_last_params.z_step));
}

void MkpCalibDialog::send_toolbar_event(bool print)
{
    if (m_plater == nullptr)
        return;
    if (print)
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_PRINT_PLATE));
    else
        wxPostEvent(m_plater, SimpleEvent(EVT_GLTOOLBAR_EXPORT_GCODE));
}

void MkpCalibDialog::restore_wall_generator()
{
    if (!m_wall_restore)
        return;
    m_wall_restore = false;
    if (m_prev_wall_generator.empty())
        return;
    std::string error;
    std::vector<std::pair<std::string, std::string>> settings;
    settings.emplace_back("wall_generator", m_prev_wall_generator);
    if (!apply_to_print_preset(settings, error))
        BOOST_LOG_TRIVIAL(error) << "MkpCalibDialog: could not restore wall generator: " << error;
}

void MkpCalibDialog::apply_values(double x, double y, double z)
{
    const double rx = std::round(x * 100.) / 100.;
    const double ry = std::round(y * 100.) / 100.;
    const double rz = std::round(z * 100.) / 100.;

    std::vector<std::pair<std::string, std::string>> settings;
    json stored = json::object();
    if (m_kind == Kind::XY) {
        settings.emplace_back("glue_offset_x", ConfigOptionFloat(rx).serialize());
        settings.emplace_back("glue_offset_y", ConfigOptionFloat(ry).serialize());
        stored["x"] = rx;
        stored["y"] = ry;
        stored["z"] = std::round(preset_float("glue_offset_z") * 100.) / 100.;
    } else {
        const double z_clamped = std::max(0., rz);
        settings.emplace_back("glue_offset_z", ConfigOptionFloat(z_clamped).serialize());
        stored["x"] = std::round(preset_float("glue_offset_x") * 100.) / 100.;
        stored["y"] = std::round(preset_float("glue_offset_y") * 100.) / 100.;
        stored["z"] = z_clamped;
    }

    std::string error;
    if (!apply_to_print_preset(settings, error)) {
        BOOST_LOG_TRIVIAL(error) << "MkpCalibDialog: could not apply the offsets: " << error;
        run_script("window.mkpCalib && window.mkpCalib.onSaveFailed();");
        return;
    }

    write_saved_values(stored.dump(2));
    BOOST_LOG_TRIVIAL(info) << "MkpCalibDialog: applied " << stored.dump();
    run_script(wxString::Format(
        "window.mkpCalib && window.mkpCalib.onSaved({x:%.3f,y:%.3f,z:%.3f});",
        preset_float("glue_offset_x"), preset_float("glue_offset_y"), preset_float("glue_offset_z")));
}

std::string MkpCalibDialog::values_path()
{
    return (boost::filesystem::path(data_dir()) / "mkp" / "calib.json").string();
}

void MkpCalibDialog::write_saved_values(const std::string &values)
{
    const boost::filesystem::path path(values_path());
    boost::system::error_code ec;
    boost::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path.string(), std::ios::trunc);
    if (!out.is_open())
        return;
    out << values;
    out.flush();
}

}} // namespace Slic3r::GUI
