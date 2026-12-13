#include "ui/SettingsAccessibility.h"

#include <commctrl.h>
#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <new>

namespace smk::ui {
namespace {

// 已在原生输入层保留独立窗口，自动化只补充自绘控件的语义，位置和焦点由系统提供。
struct AccessibleItem {
    int id; // 设置控件编号。
    CONTROLTYPEID type; // 自动化控件类型。
    const wchar_t* name; // 读屏器使用的名称。
};
constexpr AccessibleItem items[]{
    {2010, UIA_RadioButtonControlTypeId, L"6 扇区"},
    {2011, UIA_RadioButtonControlTypeId, L"8 扇区"},
    {2013, UIA_SliderControlTypeId, L"轮盘大小"},
    {2014, UIA_SliderControlTypeId, L"中心死区半径"},
    {2015, UIA_SliderControlTypeId, L"透明度（百分比）"},
    {2016, UIA_CheckBoxControlTypeId, L"快捷复制"},
    {2017, UIA_CheckBoxControlTypeId, L"捕获图片"},
    {2018, UIA_CheckBoxControlTypeId, L"开机自启动"},
    {2019, UIA_CheckBoxControlTypeId, L"管理员模式运行"},
    {2020, UIA_CheckBoxControlTypeId, L"表格文本清洗"},
    {2021, UIA_CheckBoxControlTypeId, L"换行清洗"},
    {2030, UIA_CheckBoxControlTypeId, L"突破轮盘"},
    {2031, UIA_SliderControlTypeId, L"边界缓冲区"},
    {2047, UIA_CheckBoxControlTypeId, L"使用加速节点"},
};

// 每个窗口按需创建一个提供程序。只持有窗口标识，不持有设置对象指针。
class SettingsProvider final : public IRawElementProviderSimple, public IToggleProvider,
    public ISelectionItemProvider, public IRangeValueProvider {
public:
    SettingsProvider(HWND window, const AccessibleItem& item) noexcept
        : window_(window), owner_(GetCurrentThreadId()), item_(item) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IRawElementProviderSimple))
            *out = static_cast<IRawElementProviderSimple*>(this);
        else if (iid == __uuidof(IToggleProvider) && item_.type == UIA_CheckBoxControlTypeId)
            *out = static_cast<IToggleProvider*>(this);
        else if (iid == __uuidof(ISelectionItemProvider) && item_.type == UIA_RadioButtonControlTypeId)
            *out = static_cast<ISelectionItemProvider*>(this);
        else if (iid == __uuidof(IRangeValueProvider) && item_.type == UIA_SliderControlTypeId)
            *out = static_cast<IRangeValueProvider*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto left = --references_;
        if (!left) delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* options) noexcept override {
        if (!options) return E_POINTER;
        // 使用 COM（组件对象模型）封送，让读取和操作均在控件所属的单线程单元执行。
        *options = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return UiaHostProviderFromHwnd(window_, out);
    }

    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pattern, IUnknown** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (pattern == UIA_TogglePatternId && item_.type == UIA_CheckBoxControlTypeId)
            *out = static_cast<IToggleProvider*>(this);
        else if (pattern == UIA_SelectionItemPatternId && item_.type == UIA_RadioButtonControlTypeId)
            *out = static_cast<ISelectionItemProvider*>(this);
        else if (pattern == UIA_RangeValuePatternId && item_.type == UIA_SliderControlTypeId)
            *out = static_cast<IRangeValueProvider*>(this);
        if (*out) AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* value) noexcept override {
        if (!value) return E_POINTER;
        VariantInit(value);
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (id == UIA_ControlTypePropertyId) {
            value->vt = VT_I4;
            value->lVal = item_.type;
        } else if (id == UIA_NamePropertyId) {
            value->bstrVal = SysAllocString(item_.name);
            if (!value->bstrVal) return E_OUTOFMEMORY;
            value->vt = VT_BSTR;
        } else if (id == UIA_IsControlElementPropertyId || id == UIA_IsContentElementPropertyId ||
                   id == UIA_IsEnabledPropertyId) {
            value->vt = VT_BOOL;
            value->boolVal = id == UIA_IsEnabledPropertyId && !IsWindowEnabled(window_)
                ? VARIANT_FALSE : VARIANT_TRUE;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Toggle() noexcept override { return click(); }
    HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* state) noexcept override {
        if (!state) return E_POINTER;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *state = checked() ? ToggleState_On : ToggleState_Off;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Select() noexcept override { return click(); }
    HRESULT STDMETHODCALLTYPE AddToSelection() noexcept override {
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return checked() ? S_OK : UIA_E_INVALIDOPERATION;
    }
    HRESULT STDMETHODCALLTYPE RemoveFromSelection() noexcept override {
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return checked() ? UIA_E_INVALIDOPERATION : S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* selected) noexcept override {
        if (!selected) return E_POINTER;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *selected = checked();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        // 两个单选项共享一张设置画布，没有独立的选择容器。
        return alive() ? S_OK : UIA_E_ELEMENTNOTAVAILABLE;
    }

    HRESULT STDMETHODCALLTYPE SetValue(double value) noexcept override {
        if (!alive() || !IsWindowVisible(window_)) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!IsWindowEnabled(window_)) return UIA_E_ELEMENTNOTENABLED;
        if (!std::isfinite(value) || value < number(TBM_GETRANGEMIN) || value > number(TBM_GETRANGEMAX))
            return E_INVALIDARG;
        const auto pos = std::lround(value);
        if (number(TBM_GETPOS) == pos) return S_OK;
        SendMessageW(window_, TBM_SETPOS, FALSE, pos);
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        SendMessageW(GetParent(window_), WM_HSCROLL, MAKEWPARAM(TB_THUMBPOSITION, pos),
            reinterpret_cast<LPARAM>(window_));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* value) noexcept override {
        if (!value) return E_POINTER;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *value = !IsWindowEnabled(window_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Value(double* value) noexcept override { return read(TBM_GETPOS, value); }
    HRESULT STDMETHODCALLTYPE get_Minimum(double* value) noexcept override { return read(TBM_GETRANGEMIN, value); }
    HRESULT STDMETHODCALLTYPE get_Maximum(double* value) noexcept override { return read(TBM_GETRANGEMAX, value); }
    HRESULT STDMETHODCALLTYPE get_LargeChange(double* value) noexcept override { return read(TBM_GETPAGESIZE, value); }
    HRESULT STDMETHODCALLTYPE get_SmallChange(double* value) noexcept override { return read(TBM_GETLINESIZE, value); }

    static LRESULT CALLBACK lifetime(HWND window, UINT message, WPARAM wp, LPARAM lp,
        UINT_PTR id, DWORD_PTR data) noexcept {
        if (message == WM_DESTROY) {
            // 先断开窗口关系，再释放系统事件映射，客户端仍持有的旧接口从此只返回失效。
            RemoveWindowSubclass(window, lifetime, id);
            UiaReturnRawElementProvider(window, 0, 0, nullptr);
            reinterpret_cast<SettingsProvider*>(data)->Release();
        }
        return DefSubclassProc(window, message, wp, lp);
    }

private:
    bool alive() const noexcept {
        DWORD_PTR self{};
        return owner_ == GetCurrentThreadId() && GetWindowSubclass(window_, lifetime, 1, &self)
            && self == reinterpret_cast<DWORD_PTR>(this);
    }
    HRESULT click() const noexcept {
        if (!alive() || !IsWindowVisible(window_)) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!IsWindowEnabled(window_)) return UIA_E_ELEMENTNOTENABLED;
        SendMessageW(window_, BM_CLICK, 0, 0);
        return S_OK;
    }
    bool checked() const noexcept { return SendMessageW(window_, BM_GETCHECK, 0, 0) == BST_CHECKED; }
    double number(UINT message) const noexcept { return static_cast<double>(SendMessageW(window_, message, 0, 0)); }
    HRESULT read(UINT message, double* value) const noexcept {
        if (!value) return E_POINTER;
        if (!alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *value = number(message);
        return S_OK;
    }

    std::atomic<ULONG> references_{1}; // 初始引用由控件持有。
    const HWND window_; // 自动化操作的原生输入层窗口。
    const DWORD owner_; // 窗口所属线程。
    const AccessibleItem& item_; // 固定表中的控件语义。
};
} // namespace

LRESULT settings_accessibility(HWND control, WPARAM wparam, LPARAM lparam) noexcept {
    if (static_cast<LONG>(lparam) != UiaRootObjectId) return 0;
    DWORD_PTR data{};
    Microsoft::WRL::ComPtr<SettingsProvider> provider;
    if (GetWindowSubclass(control, SettingsProvider::lifetime, 1, &data)) {
        provider = reinterpret_cast<SettingsProvider*>(data);
    } else {
        const int id = GetDlgCtrlID(control);
        for (const auto& item : items) {
            if (item.id != id) continue;
            provider.Attach(new (std::nothrow) SettingsProvider(control, item));
            if (!provider || !SetWindowSubclass(control, SettingsProvider::lifetime, 1,
                reinterpret_cast<DWORD_PTR>(provider.Get()))) return 0;
            provider.Get()->AddRef(); // 控件持有至销毁，函数的局部引用覆盖嵌套消息。
            break;
        }
    }
    return provider ? UiaReturnRawElementProvider(control, wparam, lparam, provider.Get()) : 0;
}

} // namespace smk::ui
