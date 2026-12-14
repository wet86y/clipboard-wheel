#include "ui/SettingsWindow.h"
#include "platform/windows/ShortcutIconResolver.h"
#include <commctrl.h>
#include <ole2.h>
#include <psapi.h>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace smk::ui {
// 模拟设备上下文失效，使用生产的绑定和定时恢复路径。
struct SettingsCanvasProbe {
    static bool scrolling(const SettingsWindow& s) { return s.motion_.active; }
    static bool fail(SettingsWindow& s) {
        ID2D1DCRenderTarget* target{};
        s.discard_render_resources();
        return !s.begin_dc_draw(nullptr, RECT{0,0,16,16}, &target) && s.retry_queued_;
    }
    static bool recovered(const SettingsWindow& s) {
        return s.dc_target_ && !s.retry_queued_ && s.retry_count_ == 0 && !s.render_suspended_;
    }
};
}

namespace {
using Clock = std::chrono::steady_clock;
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void pump() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// 读取合成后实际窗口表面，不调用重绘接口，避免错过刷新前残影。
struct Frame {
    int width{}, height{};
    std::vector<DWORD> pixels;
    explicit Frame(HWND page) {
        RECT rect{};
        GetClientRect(page, &rect);
        width = rect.right;
        height = rect.bottom;
        pixels.resize(static_cast<size_t>(width) * height);
        const HDC source = GetDCEx(page, nullptr, DCX_WINDOW | DCX_CACHE);
        const HDC dc = CreateCompatibleDC(source);
        BITMAPINFO info{};
        auto& h = info.bmiHeader;
        h.biSize = sizeof(h);
        h.biWidth = width;
        h.biHeight = -height;
        h.biPlanes = 1;
        h.biBitCount = 32;
        void* data{};
        const HBITMAP bitmap = CreateDIBSection(source, &info, DIB_RGB_COLORS, &data, nullptr, 0);
        const auto old = SelectObject(dc, bitmap);
        const bool copied = data && BitBlt(dc, 0, 0, width, height, source, 0, 0, SRCCOPY);
        GdiFlush();
        if (copied) std::copy_n(static_cast<const DWORD*>(data), pixels.size(), pixels.begin());
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
        ReleaseDC(page, source);
        check(copied, "读取页面失败");
        for (auto& p : pixels) p &= 0xffffff;
    }
    bool matches(const Frame& other) const { return pixels == other.pixels; }
    void save(const wchar_t* name) const {
        wchar_t folder[1024]{};
        const auto n = GetEnvironmentVariableW(L"SMK_CANVAS_EVIDENCE", folder, 1024);
        if (!n || n >= 1024) return;
        std::ofstream out(std::filesystem::path(folder) / name, std::ios::binary);
        BITMAPINFOHEADER h{};
        h.biSize = sizeof(h); h.biWidth = width; h.biHeight = -height; h.biPlanes = 1; h.biBitCount = 32;
        BITMAPFILEHEADER f{0x4d42, static_cast<DWORD>(54 + pixels.size()*4), 0, 0, 54};
        out.write(reinterpret_cast<const char*>(&f), sizeof(f));
        out.write(reinterpret_cast<const char*>(&h), sizeof(h));
        out.write(reinterpret_cast<const char*>(pixels.data()), pixels.size()*4);
        check(out.good(), "测试取证目录不可写");
    }
};

class Updates final : public smk::updater::UpdateController {
public:
    smk::updater::UpdateViewState state() const override {
        smk::updater::UpdateViewState s{};
        s.state = smk::updater::UpdateState::downloading;
        s.version = L"测试版本";
        s.status = L"正在下载更新";
        s.total = 300; s.received = 15;
        std::wstring notes;
        for (int i=0; i<60; ++i) notes += std::to_wstring(i) + L" 更新日志段落，测试中文。\r\n";
        s.release_notes = std::move(notes);
        return s;
    }
    void set_observer(Observer) override {}
    void check() override {}
    void download_or_resume() override {}
    void pause() override {}
    void continue_in_background() override {}
    void cancel() override {}
    void set_acceleration(bool) override {}
    void next_node() override {}
    bool install() override { return false; }
    void settings_closed() override {}
};

void roll(HWND page,int delta) {
    POINT pos{10,10};
    ClientToScreen(page,&pos);
    SendMessageW(page,WM_MOUSEWHEEL,MAKEWPARAM(0,static_cast<WORD>(delta)),MAKELPARAM(pos.x,pos.y));
}
unsigned setting(const wchar_t* name) {
    wchar_t value[20]{};
    const auto count = GetEnvironmentVariableW(name,value,20);
    return count && count < 20 ? static_cast<unsigned>(_wtoi(value)) : 0;
}
void sample(const char* stage) {
    auto process = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX mem{};
    GetProcessMemoryInfo(process,reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),sizeof(mem));
    DWORD handles{};
    GetProcessHandleCount(process,&handles);
    std::cout << stage << " tick_ms=" << GetTickCount64() << " gdi=" << GetGuiResources(process,GR_GDIOBJECTS)
        << " user=" << GetGuiResources(process,GR_USEROBJECTS) << " handles=" << handles
        << " working_bytes=" << mem.WorkingSetSize << " private_bytes=" << mem.PrivateUsage << std::endl;
}
void verify() {
    Updates updates;
    smk::ui::SettingsWindow s;
    smk::core::AppSettings model;
    check(s.create(GetModuleHandleW(nullptr),{},&updates,L"2.2.3"),"创建设置窗口失败");
    s.show(model); pump();
    HWND root = FindWindowW(L"SuperMiddleKeyNativeSettings",nullptr);
    check(root && IsWindowVisible(root),"未找到测试窗口");
    const auto tab = [&](int i) {
        SendMessageW(root,WM_COMMAND,MAKEWPARAM(2060+i,BN_CLICKED),reinterpret_cast<LPARAM>(GetDlgItem(root,2060+i)));
        pump();
    };
    const auto first = GetDlgItem(root,3000);
    // 中间帧与输入层位置必须同步。依靠窗口唤醒采样，避免固定休眠吞掉动画帧。
    const auto settle = [&](HWND page, const Frame* reference = nullptr) {
        const auto start = Clock::now();
        int frames = 0, previous = 0;
        const auto layer = GetWindow(page,GW_CHILD);
        const bool animated = smk::ui::SettingsCanvasProbe::scrolling(s);
        do {
            pump();
            if (reference) {
                POINT p{};
                MapWindowPoints(layer,page,&p,1);
                const int offset = -p.y;
                if (offset != previous) {
                    check(offset > previous && offset < reference->height,"滚动中间帧偏移不连续");
                    const Frame current(page);
                    const int end = current.width-MulDiv(12,GetDpiForWindow(page),96);
                    for (int y=0;y<current.height-offset;++y)
                        check(std::equal(current.pixels.begin()+y*current.width,current.pixels.begin()+y*current.width+end,
                            reference->pixels.begin()+(y+offset)*current.width),"中间帧与实际点击位置不同步");
                    previous = offset;
                    ++frames;
                }
            }
            check(Clock::now()-start < std::chrono::seconds(2),"滚动动画未停止");
            if (!smk::ui::SettingsCanvasProbe::scrolling(s)) break;
            MsgWaitForMultipleObjectsEx(0,nullptr,20,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
        } while (true);
        if (reference) {
            std::cout << "单格滚动不同位置数=" << frames << " 耗时毫秒="
                << std::chrono::duration<double,std::milli>(Clock::now()-start).count() << std::endl;
            check(!animated || frames >= 2,"普通滚轮缺少过渡帧");
        }
    };
    Frame initial(first);
    check(std::count(initial.pixels.begin(),initial.pixels.end(),0x0b64f6UL)>100,"基础页缺少滑块或开关");
    initial.save(L"basic.bmp");
    for (int i=0;i<3;++i) {
        tab(i);
        HWND page = GetDlgItem(root,3000+i);
        Frame top(page);
        roll(page,-120);
        const Frame mid(page);
        check(mid.matches(top),"滚轮处理期间出现旧背景与新控件混合帧");
        settle(page,&top);
        const Frame down(page);
        check(!down.matches(top),"滚动后未显示新画面");
        const int step = MulDiv(48,GetDpiForWindow(page),96);
        for (int y=0;y<down.height-step;++y) {
            const int end = down.width-MulDiv(12,GetDpiForWindow(page),96);
            check(std::equal(down.pixels.begin()+y*down.width,down.pixels.begin()+y*down.width+end,
                top.pixels.begin()+(y+step)*down.width),"页面滚动时文字、背景或控件不同步");
        }
        roll(page,120);
        const Frame up(page);
        check(up.matches(down),"反向滚动出现重影");
        settle(page);
        check(Frame(page).matches(top),"往返滚动后画面不一致");
        mid.save(i==0 ? L"basic-mid.bmp" : i==1 ? L"wheel-mid.bmp" : L"about-mid.bmp");
        down.save(i==0 ? L"basic-down.bmp" : i==1 ? L"wheel-down.bmp" : L"about-down.bmp");
        if (i==0) up.save(L"basic-up.bmp");
    }
    tab(0);
    roll(first,-120); roll(first,-120); roll(first,120);
    settle(first);
    roll(first,120); settle(first);
    check(initial.matches(Frame(first)),"快速连续输入和反向输入累计错误");
    roll(first,-120);
    tab(1);
    check(!smk::ui::SettingsCanvasProbe::scrolling(s),"切页没有停止滚动");
    tab(0);
    roll(first,-2400); settle(first);
    SendMessageW(root,WM_CLOSE,0,0); pump();
    s.show(model); pump();
    const Frame reopened(first);
    reopened.save(L"reopen.bmp");
    check(reopened.matches(initial),"同尺寸重开未还原页面");
    // 局部更新后，控制面板的其他区域必须逐像素保留。
    const HWND slider = GetDlgItem(GetDlgItem(first,3100),2013);
    SendMessageW(slider,TBM_SETPOS,TRUE,240); pump();
    const Frame changed(first);
    check(!changed.matches(initial),"半径调节未刷新");
    const int bottom = MulDiv(300,GetDpiForWindow(first),96);
    check(std::equal(changed.pixels.begin()+bottom*changed.width,changed.pixels.end(),
        initial.pixels.begin()+bottom*initial.width),"局部刷新损坏了其他分组");
    SendMessageW(slider,TBM_SETPOS,TRUE,180); pump();
    check(Frame(first).matches(initial),"拖动滑块还原后画面不一致");
    check(smk::ui::SettingsCanvasProbe::fail(s),"绘制失败没有安排重试");
    const auto deadline = GetTickCount64()+1500;
    while (!smk::ui::SettingsCanvasProbe::recovered(s) && GetTickCount64()<deadline) { pump(); Sleep(5); }
    check(smk::ui::SettingsCanvasProbe::recovered(s) && initial.matches(Frame(first)),"画布未自动恢复");

    // 通过窗口消息验证不同缩放下的布局和裁剪。真实跨屏切换仍需人工验收。
    RECT original{}; GetWindowRect(root,&original);
    const auto original_dpi = GetDpiForWindow(root);
    for (const int scale : {96,120,144,192}) {
        RECT size{0,0,760*scale/96,640*scale/96};
        SendMessageW(root,WM_DPICHANGED,MAKEWPARAM(scale,scale),reinterpret_cast<LPARAM>(&size));
        pump();
        for (int i=0; i<3; ++i) {
            tab(i);
            const HWND page = GetDlgItem(root,3000+i);
            roll(page,-2400); settle(page);
            RECT bounds{}; GetClientRect(page,&bounds);
            const HWND tail = GetDlgItem(GetDlgItem(page,3100+i),i==0 ? 2019 : i==1 ? 2038 : 2040);
            RECT box{}; GetWindowRect(tail,&box);
            MapWindowPoints(nullptr,page,reinterpret_cast<POINT*>(&box),2);
            check(tail && IsWindowVisible(tail) && box.top>=0 && box.bottom<=bounds.bottom,
                "缩放后末端控件超出视口");
            roll(page,2400); settle(page);
        }
    }
    SendMessageW(root,WM_DPICHANGED,MAKEWPARAM(original_dpi,original_dpi),reinterpret_cast<LPARAM>(&original));
    tab(0); pump();
    check(initial.matches(Frame(first)),"缩放往返后页面未复原");
    const auto rounds = setting(L"SMK_CANVAS_CYCLES");
    const auto seconds = setting(L"SMK_CANVAS_SCROLL_SECONDS");
    sample("warm");
    for (unsigned i=0;i<rounds;++i) {
        SendMessageW(root,WM_CLOSE,0,0); pump();
        s.show(model); pump();
        if ((i+1)%250 == 0) sample("reopen");
    }
    for (unsigned i=0;i<rounds;++i) {
        tab((i+1)%3);
        if ((i+1)%250 == 0) sample("tab");
    }
    tab(0);
    std::vector<double> ms;
    const auto begin = Clock::now();
    do {
        const auto start = Clock::now();
        roll(first,(ms.size()/12)%2 ? 60 : -60);
        pump(); GdiFlush();
        const auto end = Clock::now();
        ms.push_back(std::chrono::duration<double,std::milli>(end-start).count());
        if (seconds && ms.size()%120 == 0) {
            check(initial.matches(Frame(first)),"连续滚动后页面漂移");
            if (ms.size()%6000 == 0) sample("scroll");
        }
        if (seconds) Sleep(5);
    } while (ms.size()<120 || Clock::now()-begin<std::chrono::seconds(seconds));
    std::sort(ms.begin(),ms.end());
    std::cout<<"滚动样本="<<ms.size()<<" 中位毫秒="<<ms[ms.size()/2]<<" 第95百分位毫秒="<<ms[ms.size()*95/100]
        <<" 最大毫秒="<<ms.back()<<std::endl;
    SendMessageW(root,WM_CLOSE,0,0); pump();
    sample("hidden");
    const auto until = Clock::now()+std::chrono::seconds(setting(L"SMK_CANVAS_IDLE_SECONDS"));
    auto next = Clock::now();
    while (Clock::now()<until) {
        pump();
        if (Clock::now()>=next) { sample("idle"); next+=std::chrono::minutes(5); }
        MsgWaitForMultipleObjects(0,nullptr,FALSE,1000,QS_ALLINPUT);
    }
    sample("end");
}
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto old = GetThreadDesktop(GetCurrentThreadId());
    const auto name = L"SmkCanvas"+std::to_wstring(GetCurrentProcessId());
    const auto desk = CreateDesktopW(name.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);
    if (!desk || !SetThreadDesktop(desk) || FAILED(OleInitialize(nullptr))) return EXIT_FAILURE;
    int status = 0;
    try { verify(); } catch (const std::exception& ex) { std::cerr<<ex.what()<<std::endl; status=1; }
    smk::windows::shutdown_shortcut_icons(3000);
    OleUninitialize(); SetThreadDesktop(old); CloseDesktop(desk);
    return status;
}
