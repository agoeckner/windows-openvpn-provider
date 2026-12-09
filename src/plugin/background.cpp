// Background task and activation factory. The platform activates OvpnPlugin.VpnBackgroundTask
// in-process (windows.activatableClass.inProcessServer) inside the hidden app-container host,
// and calls Run once per VPN platform event.

#include "diag.hpp"

#include <windows.h>
#include <roapi.h>
#include <winstring.h>

#include <winrt/base.h>
#include <winrt/Windows.ApplicationModel.Background.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Networking.Vpn.h>

#include <mutex>

using namespace winrt;
using namespace winrt::Windows::ApplicationModel::Background;
using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::Networking::Vpn;

namespace ovpn::plugin {
IVpnPlugIn make_plugin(); // plugin.cpp
}

namespace {

constexpr wchar_t kClassId[] = L"OvpnPlugin.VpnBackgroundTask";
constexpr wchar_t kPluginKey[] = L"OvpnPlugin.Plugin";
std::mutex g_plugin_mutex;

struct VpnBackgroundTask : implements<VpnBackgroundTask, IBackgroundTask>
{
    void Run(IBackgroundTaskInstance const &task)
    {
        auto deferral = task.GetDeferral();
        try
        {
            // Session state must survive between events: keep one plug-in per process.
            IVpnPlugIn plugin{nullptr};
            {
                std::lock_guard lk(g_plugin_mutex);
                auto props = CoreApplication::Properties();
                if (props.HasKey(kPluginKey))
                    plugin = props.Lookup(kPluginKey).as<IVpnPlugIn>();
                else
                {
                    ovpn::diag::log("creating plug-in (pid " + std::to_string(GetCurrentProcessId()) + ")");
                    plugin = ovpn::plugin::make_plugin();
                    props.Insert(kPluginKey, plugin);
                }
            }
            VpnChannel::ProcessEventAsync(plugin, task.TriggerDetails());
        }
        catch (const hresult_error &e)
        {
            ovpn::diag::log("ERROR in background task: " + ovpn::diag::narrow(e.message().c_str()));
        }
        catch (const std::exception &e)
        {
            ovpn::diag::log(std::string("ERROR in background task: ") + e.what());
        }
        catch (...)
        {
            ovpn::diag::log("ERROR in background task: unknown");
        }
        deferral.Complete();
    }
};

struct TaskFactory : implements<TaskFactory, winrt::Windows::Foundation::IActivationFactory>
{
    winrt::Windows::Foundation::IInspectable ActivateInstance()
    {
        return make<VpnBackgroundTask>();
    }
};

} // namespace

// No DllCanUnloadNow: keeping the DLL loaded keeps session state and the ETW registration.
extern "C" HRESULT __stdcall DllGetActivationFactory(HSTRING classId, void **factory) noexcept
{
    try
    {
        *factory = nullptr;
        uint32_t len = 0;
        const wchar_t *s = WindowsGetStringRawBuffer(classId, &len);
        if (std::wstring_view(s, len) != kClassId)
            return CLASS_E_CLASSNOTAVAILABLE;
        ovpn::diag::init();
        winrt::Windows::Foundation::IActivationFactory f = make<TaskFactory>();
        *factory = detach_abi(f);
        return S_OK;
    }
    catch (...)
    {
        return to_hresult();
    }
}
