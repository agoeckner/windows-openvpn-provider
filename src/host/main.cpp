// Hidden app-container host for the VPN background task.
// The platform activates OvpnPlugin.VpnBackgroundTask in-process from the plug-in DLL;
// this exe only has to run CoreApplication (see the WireGuard report, section 1).
#include <windows.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>

using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Core;

namespace {
struct View : implements<View, IFrameworkView>
{
    void Initialize(CoreApplicationView const &) {}
    void Load(hstring const &) {}
    void Run() {}
    void SetWindow(winrt::Windows::UI::Core::CoreWindow const &) {}
    void Uninitialize() {}
};

struct ViewSource : implements<ViewSource, IFrameworkViewSource>
{
    IFrameworkView CreateView() { return make<View>(); }
};
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    // MTA must be initialised before CoreApplication, or Run fails with RPC_E_WRONG_THREAD.
    init_apartment(apartment_type::multi_threaded);
    CoreApplication::Run(make<ViewSource>());
    return 0;
}
