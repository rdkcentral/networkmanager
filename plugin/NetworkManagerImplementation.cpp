/**
* If not stated otherwise in this file or this component's LICENSE
* file the following copyright and licenses apply:
*
* Copyright 2023 RDK Management
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
**/

#include <thread>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <utility>
#include "NetworkManagerImplementation.h"
#include "NetworkManagerDiagnosticsJson.h"

#ifdef USE_CONNECTIVITYCHECKMGR
#include <strings.h>
#include "rfcapi.h"
#endif

#if USE_TELEMETRY
#include "NetworkManagerJsonEnum.h"
#include <telemetry_busmessage_sender.h>
#endif

using namespace WPEFramework;
using namespace WPEFramework::Plugin;
using namespace NetworkManagerLogger;

#define CIDR_NETMASK_IP_LEN 32
#define SSID_COMMAND        "wpa_cli status"
#define SIGNAL_POLL_COMMAND "wpa_cli signal_poll"

namespace WPEFramework
{
    namespace Plugin
    {
        extern NetworkManagerImplementation* _instance;
        SERVICE_REGISTRATION(NetworkManagerImplementation, NETWORKMANAGER_MAJOR_VERSION, NETWORKMANAGER_MINOR_VERSION, NETWORKMANAGER_PATCH_VERSION);

        NetworkManagerImplementation::NetworkManagerImplementation()
        {
            const auto tEntry = std::chrono::steady_clock::now();
            /* Initialize STUN Endpoints */
            m_stunEndpoint = "stun.l.google.com";
            m_stunPort = 19302;
            m_stunBindTimeout = 30;
            m_stunCacheTimeout = 0;
            m_defaultInterface = "";
            m_publicIP = "";
            m_ethConnected.store(false);
            m_wlanConnected.store(false);
            m_ethEnabled.store(false);
            m_wlanEnabled.store(false);
            m_ethDisconnectedForSleep.store(false);
            m_wlanDisconnectedForSleep.store(false);

            /* Set NetworkManager Out-Process name to be NWMgrPlugin */
            Core::ProcessInfo().Name("NWMgrPlugin");

            /* Initialize Network Manager */
            NetworkManagerLogger::Init();
            SYSLOG(::WPEFramework::Logging::Startup, (_T("[NWMGR] NWMgrPlugin Out-Of-Process Instantiation; SHA: ") _T(EXPAND_AND_QUOTE(PLUGIN_BUILD_REFERENCE))));
            m_processMonThread = std::thread(&NetworkManagerImplementation::processMonitor, this, NM_PROCESS_MONITOR_INTERVAL_SEC);
            
            /* Start dedicated event dispatch thread */
            m_eventThreadStop.store(false);
            m_eventThread = std::thread(&NetworkManagerImplementation::eventThreadFunction, this);
            NMLOG_INFO("Event dispatch thread started");

            m_diagnostics.reset(new Diagnostics::Engine(std::make_shared<Diagnostics::ProcessRunner>()));
            
            #if USE_TELEMETRY
                // Initialize Telemetry T2 for NwMgrPlugin
                t2_init("NwMgrPlugin");
            #endif
            NMLOG_INFO("NetworkManagerImplementation instance time %lld ms", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tEntry).count()));
        }

        NetworkManagerImplementation::~NetworkManagerImplementation()
        {
            NMLOG_INFO("NetworkManager Out-Of-Process Shutdown/Cleanup");
            // Kills running ping/traceroute children and releases callbacks without calling Completed().
            m_diagnostics.reset();
            m_powerClient.reset();
#ifdef USE_CONNECTIVITYCHECKMGR
            if (connectivityClient) {
                // Clear the handler first so no in-flight callback can reach this
                // (partially-destroyed) object, then tear down the COM-RPC client.
                connectivityClient->SetInternetStatusChangeHandler(nullptr);
                connectivityClient.reset();
            }
#endif
            if(!m_useConnectivityCheckMgr)
            {
                connectivityMonitor.stopConnectivityMonitor();
            }
            _instance = nullptr;
            platform_deinit();
            if(m_registrationThread.joinable())
            {
                m_registrationThread.join();
            }
            /* Stop WiFi Signal Monitoring */
            stopWiFiSignalQualityMonitor();

            /* Stop event dispatch thread */
            {
                std::unique_lock<std::mutex> lock(m_eventMutex);
                m_eventThreadStop.store(true);
                m_eventCondVar.notify_one();
            }
            if (m_eventThread.joinable()) {
                m_eventThread.join();
                NMLOG_INFO("Event dispatch thread stopped");
            }

            {
                std::unique_lock<std::mutex> lock(m_processMonMutex);
                m_processMonThreadStop.store(true);
                m_processMonCondVar.notify_one();
            }

            if (m_processMonThread.joinable()) {
                m_processMonThread.join();
            }
        }
        /**
         * Register a notification callback
         */
        uint32_t NetworkManagerImplementation::Register(INetworkManager::INotification *notification)
        {
            LOG_ENTRY_FUNCTION();
            _notificationLock.Lock();

            // Make sure we can't register the same notification callback multiple times
            if (std::find(_notificationCallbacks.begin(), _notificationCallbacks.end(), notification) == _notificationCallbacks.end()) {
                _notificationCallbacks.push_back(notification);
                notification->AddRef();
            }

            _notificationLock.Unlock();

            return Core::ERROR_NONE;
        }

        /**
         * Unregister a notification callback
         */
        uint32_t NetworkManagerImplementation::Unregister(INetworkManager::INotification *notification)
        {
            LOG_ENTRY_FUNCTION();
            _notificationLock.Lock();

            // Make sure we can't register the same notification callback multiple times
            auto itr = std::find(_notificationCallbacks.begin(), _notificationCallbacks.end(), notification);
            if (itr != _notificationCallbacks.end()) {
                (*itr)->Release();
                _notificationCallbacks.erase(itr);
            }

            _notificationLock.Unlock();

            return Core::ERROR_NONE;
        }

        uint32_t NetworkManagerImplementation::Configure(const string configLine)
        {
            LOG_ENTRY_FUNCTION();
            Configuration config;
            if(configLine.empty())
            {
                SYSLOG(::WPEFramework::Logging::Shutdown, (_T("config line is empty")));
                return Core::ERROR_GENERAL;
            }
            else
            {
                SYSLOG(::WPEFramework::Logging::Startup, (_T("Loading incoming configuration")));
                config.FromString(configLine);
            }

            NetworkManagerLogger::SetLevel(static_cast <NetworkManagerLogger::LogLevel>(config.loglevel.Value()));
            NMLOG_DEBUG("loglevel %d", config.loglevel.Value());

            /* Resolve the connectivity backend at runtime (replaces the old
             * USE_CONNECTIVITY_CHECK_MGR compile-time macro). */
            m_useConnectivityCheckMgr = resolveConnectivityCheckMgrEnabled(config);
#ifdef USE_CONNECTIVITYCHECKMGR
            if(m_useConnectivityCheckMgr)
            {
                /* Stop the built-in monitor (started by its constructor) so it does
                 * not run alongside the delegation client. */
                connectivityMonitor.stopConnectivityMonitor();
                if(!connectivityClient)
                    connectivityClient.reset(new NetworkManagerConnectivityClient());
                connectivityClient->SetInternetStatusChangeHandler(
                    [this](const Exchange::INetworkManager::InternetStatus status, const std::string& reason) {
                        OnDelegatedInternetStatusChange(status, reason);
                    });
                {
                    std::lock_guard<std::mutex> lock(m_bridgedStatusMutex);
                    m_hasBridgedInternetStatus = false;
                    m_lastBridgedInternetStatus = Exchange::INetworkManager::INTERNET_UNKNOWN;
                }
                NMLOG_INFO("Connectivity delegated to ConnectivityCheckMgr (runtime selection)");
            }
#endif

            /* STUN configuration copy */
            m_stunEndpoint = config.stun.stunEndpoint.Value();
            m_stunPort = config.stun.port.Value();
            m_stunBindTimeout = config.stun.interval.Value();

            NMLOG_INFO("stun endpoint %s", m_stunEndpoint.c_str());
            NMLOG_DEBUG("stun port %d", m_stunPort);
            NMLOG_DEBUG("stun interval %d", m_stunBindTimeout);


            /* Connectivity monitor endpoints configuration */
            std::vector<std::string> connectEndpts;
            if(!config.connectivityConf.endpoint_1.Value().empty()) {
                NMLOG_INFO("connectivity endpoint 1 %s", config.connectivityConf.endpoint_1.Value().c_str());
                connectEndpts.push_back(config.connectivityConf.endpoint_1.Value().c_str());
            }
            if(!config.connectivityConf.endpoint_2.Value().empty()) {
                NMLOG_DEBUG("connectivity endpoint 2 %s", config.connectivityConf.endpoint_2.Value().c_str());
                connectEndpts.push_back(config.connectivityConf.endpoint_2.Value().c_str());
            }
            if(!config.connectivityConf.endpoint_3.Value().empty()) {
                NMLOG_DEBUG("connectivity endpoint 3 %s", config.connectivityConf.endpoint_3.Value().c_str());
                connectEndpts.push_back(config.connectivityConf.endpoint_3.Value().c_str());
            }
            if(!config.connectivityConf.endpoint_4.Value().empty()) {
                NMLOG_DEBUG("connectivity endpoint 4 %s", config.connectivityConf.endpoint_4.Value().c_str());
                connectEndpts.push_back(config.connectivityConf.endpoint_4.Value().c_str());
            }
            if(!config.connectivityConf.endpoint_5.Value().empty()) {
                NMLOG_DEBUG("connectivity endpoint 5 %s", config.connectivityConf.endpoint_5.Value().c_str());
                connectEndpts.push_back(config.connectivityConf.endpoint_5.Value().c_str());
            }

            /* Only seed endpoints when none are active; endpoints restored from the
             * EndpointManager cache on restart must not be overwritten. */
            if (!m_useConnectivityCheckMgr && connectivityMonitor.getConnectivityMonitorEndpoints().size() < 1)
            {
                if (connectEndpts.size() < 1)
                {
                    std::vector<std::string> backup;
                    NMLOG_INFO("Connectivity endpoints are empty in config; use the default");
                    backup.push_back("http://clients3.google.com/generate_204");
                    connectivityMonitor.setConnectivityMonitorEndpoints(backup);
                }
                else
                {
                    NMLOG_INFO("Use the connectivity endpoint from config");
                    connectivityMonitor.setConnectivityMonitorEndpoints(connectEndpts);
                }
            }

            /* As all the configuration is set, lets instantiate platform */
            NetworkManagerImplementation::platform_init();
            /* change gnome networkmanager or netsrvmgr logg level */
            NetworkManagerImplementation::platform_logging(static_cast <NetworkManagerLogger::LogLevel>(config.loglevel.Value()));
            m_powerClient.reset(new NetworkManagerPowerClient(*this));
            return(Core::ERROR_NONE);
        }

        /* @brief Resolve whether internet-connectivity queries are delegated to the
         *        ConnectivityCheckMgr plugin. Precedence: RFC feature flag (when the
         *        RFC API is compiled in) -> config-line fallback -> default false. */
        bool NetworkManagerImplementation::resolveConnectivityCheckMgrEnabled(const Configuration& config) const
        {
            LOG_ENTRY_FUNCTION();
#ifdef USE_CONNECTIVITYCHECKMGR
            RFC_ParamData_t rfcParam = {0};
            WDMP_STATUS wdmpStatus = getRFCParameter(const_cast<char*>("NetworkManager"),
                "Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ConnectivityCheckMgr.Enable",
                &rfcParam);
            if (wdmpStatus == WDMP_SUCCESS || wdmpStatus == WDMP_ERR_DEFAULT_VALUE)
            {
                bool enabled = (0 == strcasecmp(rfcParam.value, "true"));
                NMLOG_INFO("RFC ConnectivityCheckMgr.Enable = '%s' -> %s", rfcParam.value,
                           enabled ? "delegate" : "internal monitor");
                return enabled;
            }
#else
            (void)config;
            NMLOG_INFO("ConnectivityCheckMgr delegation not compiled in; using built-in monitor");
#endif
            return false;
        }

        /* @brief Get STUN Endpoint to be used for identifying Public IP */
        uint32_t NetworkManagerImplementation::GetStunEndpoint (string &endpoint /* @out */, uint32_t& port /* @out */, uint32_t& bindTimeout /* @out */, uint32_t& cacheTimeout /* @out */) const
        {
            LOG_ENTRY_FUNCTION();
            endpoint = m_stunEndpoint;
            port = m_stunPort;
            bindTimeout = m_stunBindTimeout;
            cacheTimeout = m_stunCacheTimeout;
            return Core::ERROR_NONE;
        }

        /* @brief Set STUN Endpoint to be used to identify Public IP */
        uint32_t NetworkManagerImplementation::SetStunEndpoint (const string& endpoint /* @in */, const uint32_t port /* @in */, const uint32_t bindTimeout /* @in */, const uint32_t cacheTimeout /* @in */)
        {
            LOG_ENTRY_FUNCTION();

            // If no parameters are provided, return error
            if (endpoint.empty() && port == 0 && bindTimeout == 0 && cacheTimeout == 0) {
                NMLOG_WARNING("No parameters provided to update STUN Endpoint");
                return Core::ERROR_BAD_REQUEST;
            }

            // If port is provided but is 0, reject as invalid
            if (port == 0 && !endpoint.empty()) {
                NMLOG_WARNING("Invalid STUN port: 0");
                return Core::ERROR_BAD_REQUEST;
            }

            if (!endpoint.empty())
                m_stunEndpoint = endpoint;

            if (0 != port)
                m_stunPort = port;

            if (0 != bindTimeout)
                m_stunBindTimeout = bindTimeout;

            if (0 != cacheTimeout)
                m_stunCacheTimeout = cacheTimeout;

            return Core::ERROR_NONE;
        }

        /* @brief Get ConnectivityTest Endpoints */
        uint32_t NetworkManagerImplementation::GetConnectivityTestEndpoints(IStringIterator*& endpoints/* @out */) const
        {
            LOG_ENTRY_FUNCTION();
            /* Endpoints are owned by ConnectivityCheckMgr when delegation is active. */
            if(m_useConnectivityCheckMgr)
            {
                NMLOG_WARNING("GetConnectivityTestEndpoints is not supported while connectivity is delegated to ConnectivityCheckMgr");
                return Core::ERROR_NOT_SUPPORTED;
            }

            std::vector<std::string> tmpEndpoints;
            tmpEndpoints = connectivityMonitor.getConnectivityMonitorEndpoints();
            endpoints = (Core::Service<RPC::StringIterator>::Create<RPC::IStringIterator>(tmpEndpoints));
            if(endpoints == nullptr) {
                return Core::ERROR_GENERAL;
            }

            return Core::ERROR_NONE;
        }

        /* @brief Set ConnectivityTest Endpoints */
        uint32_t NetworkManagerImplementation::SetConnectivityTestEndpoints(IStringIterator* const endpoints /* @in */)
        {
            LOG_ENTRY_FUNCTION();
            /* Endpoints are owned by ConnectivityCheckMgr when delegation is active. */
            if(m_useConnectivityCheckMgr)
            {
                NMLOG_WARNING("SetConnectivityTestEndpoints is not supported while connectivity is delegated to ConnectivityCheckMgr");
                return Core::ERROR_NOT_SUPPORTED;
            }

            std::vector<std::string> tmpEndpoints;

            if(endpoints && (endpoints->Count() >= 1))
            {
                string endpoint{};
                while(endpoints->Next(endpoint))
                {
                    /* The url must be atleast 7 letters to be a valid `http://` url */
                    if(!endpoint.empty() && endpoint.size() > 7)
                    {
                        tmpEndpoints.push_back(endpoint);
                    }
                }
                connectivityMonitor.setConnectivityMonitorEndpoints(tmpEndpoints);
            }
            return Core::ERROR_NONE;
        }

        /* @brief Get Internet Connectivty Status */
        uint32_t NetworkManagerImplementation::IsConnectedToInternet(string &ipversion /* @inout */, string &interface /* @inout */, InternetStatus &result /* @out */, string& reason /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            reason.clear();
            Exchange::INetworkManager::IPVersion curlIPversion = Exchange::INetworkManager::IP_ADDRESS_V4;
            bool ipVersionNotSpecified = false;

            if(!ipversion.empty() && ipversion != "IPv4" && ipversion != "IPv6")
            {
                NMLOG_WARNING("Invalid Ipversion argument %s", ipversion.c_str());
                return Core::ERROR_BAD_REQUEST;
            }
            else
            {
                if(ipversion == "IPv4")
                    curlIPversion = Exchange::INetworkManager::IP_ADDRESS_V4;
                else if(ipversion == "IPv6")
                    curlIPversion = Exchange::INetworkManager::IP_ADDRESS_V6;
                else
                    ipVersionNotSpecified = true;
            }

            if(!interface.empty()&& interface != "wlan0" && interface != "eth0")
            {
                NMLOG_WARNING("Invalid Interface argument %s", interface.c_str());
                return Core::ERROR_BAD_REQUEST;
            }

#ifdef USE_CONNECTIVITYCHECKMGR
            if(m_useConnectivityCheckMgr)
            {
                (void)ipVersionNotSpecified;
                result = connectivityClient ? connectivityClient->getInternetState(reason)
                                            : Exchange::INetworkManager::INTERNET_UNKNOWN;
            }
            else
#endif
            {
                result = connectivityMonitor.getInternetState(interface, curlIPversion, ipVersionNotSpecified);
            }
            if (Exchange::INetworkManager::IP_ADDRESS_V6 == curlIPversion)
                ipversion = "IPv6";
            else
                ipversion = "IPv4";

            if(interface.empty())
                interface = getDefaultInterface();

            return Core::ERROR_NONE;
        }

        /* @brief Get Authentication URL if the device is behind Captive Portal */
        uint32_t NetworkManagerImplementation::GetCaptivePortalURI(string &uri /* @out */) const
        {
            LOG_ENTRY_FUNCTION();
#ifdef USE_CONNECTIVITYCHECKMGR
            if(m_useConnectivityCheckMgr)
                uri = connectivityClient ? connectivityClient->getCaptivePortalURI() : std::string();
            else
#endif
                uri = connectivityMonitor.getCaptivePortalURI();
            return Core::ERROR_NONE;
        }

        /* @brief Get the active Interface used for external world communication */
        uint32_t NetworkManagerImplementation::GetPrimaryInterface (string& interface /* @out */, InterfaceType& type /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            if(m_ethEnabled.load() && m_ethConnected.load())
            {
                interface = "eth0";
                type = INTERFACE_TYPE_ETHERNET;
            }
            else if(m_wlanEnabled.load() && m_wlanConnected.load())
            {
                interface = "wlan0";
                type = INTERFACE_TYPE_WIFI;
            }
            else
            {
                interface = ""; // no active interface
                type = INTERFACE_TYPE_UNKNOWN;
            }

            NMLOG_DEBUG("Primary interface: %s (type=%d), eth0: [enabled=%d, connected=%d], wlan0: [enabled=%d, connected=%d]", 
                        interface.c_str(), static_cast<int>(type), m_ethEnabled.load(), m_ethConnected.load(), m_wlanEnabled.load(), m_wlanConnected.load());

            setDefaultInterface(interface);
            return Core::ERROR_NONE;
        }

        /* @brief Get the Public IP used for external world communication */
        uint32_t NetworkManagerImplementation::GetPublicIP (string& interface /* @inout */, string &ipversion /* @inout */,  string& ipaddress /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            stun::bind_result result;
            bool isIPv6 = (ipversion == "IPv6");

            // Either Interface must be connected to get the public IP
            if (!(m_ethConnected.load() || m_wlanConnected.load()))
            {
                NMLOG_WARNING("No interface Connected");
                return Core::ERROR_GENERAL;
            }

            stun::protocol  proto (isIPv6 ? stun::protocol::af_inet6  : stun::protocol::af_inet);
            if(stunClient.bind(m_stunEndpoint, m_stunPort, interface, proto, m_stunBindTimeout, m_stunCacheTimeout, result))
            {
                if (isIPv6)
                    ipversion = "IPv6";
                else
                    ipversion = "IPv4";

                if (interface.empty())
                    interface = getDefaultInterface();

                ipaddress = result.public_ip;
#if USE_TELEMETRY
                if(ipversion == "IPv4")
                {
                    NMLOG_INFO("NM_PUBLIC_IPV4 = %s", ipaddress.c_str());
                    logTelemetry("NM_PUBLIC_IPV4", ipaddress);
                }
                else
                {
                    NMLOG_INFO("NM_PUBLIC_IPV6 = %s", ipaddress.c_str());
                    logTelemetry("NM_PUBLIC_IPV6", ipaddress);
                }
#endif
                return Core::ERROR_NONE;
            }
            else
            {
                NMLOG_ERROR("stun bind failed for endpoint %s:%d", m_stunEndpoint.c_str(), m_stunPort);
                return Core::ERROR_GENERAL;
            }
        }

        /* @brief Set the network manager plugin log level */
        uint32_t NetworkManagerImplementation::SetLogLevel(const Logging& level /* @in */)
        {
            LOG_ENTRY_FUNCTION();
            NetworkManagerLogger::SetLevel(static_cast<NetworkManagerLogger::LogLevel>(level));
            platform_logging(static_cast<NetworkManagerLogger::LogLevel>(level));
            NMLOG_DEBUG("loglevel %d", level);
            return Core::ERROR_NONE;
        }

        /* @brief Get the network manager plugin log level */
        uint32_t NetworkManagerImplementation::GetLogLevel(Logging& level /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            LogLevel inLevel;
            NetworkManagerLogger::GetLevel(inLevel);

            level = static_cast<Logging>(inLevel);
            return Core::ERROR_NONE;
        }

        namespace {
            // Names one diagnostics request in the log: the caller's guid plus a sequence number, so that requests
            // with an empty or repeated guid can still be told apart.
            string DiagnosticsTag(const string& guid)
            {
                static std::atomic<uint32_t> sequence(0);
                return guid + "#" + std::to_string(++sequence);
            }
        }

        uint32_t NetworkManagerImplementation::submitPing(const string& ipversion, const string& endpoint,
                                                          const uint32_t count, const uint16_t timeout,
                                                          const string& guid, const Notify notify, PingDone done,
                                                          Dropped dropped)
        {
            if ((ipversion != "IPv4" && ipversion != "IPv6") || !Diagnostics::IsValidEndpoint(endpoint))
            {
                NMLOG_WARNING("Invalid arguments: ipversion=%s, endpoint of %zu bytes rejected",
                              ipversion.c_str(), endpoint.size());
                return Core::ERROR_BAD_REQUEST;
            }

            const bool ipv6 = (ipversion == "IPv6");
            Diagnostics::Engine::Job job;
            job.argv = Diagnostics::PingArgs(ipv6, count, timeout, endpoint);
            job.tag = DiagnosticsTag(guid);
            job.deadline = Diagnostics::PingDeadline(count, timeout);
            job.notify = notify;
            job.onDone = [endpoint, done](const Diagnostics::ProcessResult& result) {
                const PingResult ping = Diagnostics::ParsePing(result);
                NMLOG_DEBUG("Ping to %s finished, success=%d", endpoint.c_str(), ping.success);
                done(Core::ERROR_NONE, ping);
            };
            job.onDrop = std::move(dropped);

            const string tag = job.tag;
            const uint32_t rc = m_diagnostics->Submit(Diagnostics::Engine::Kind::PING, std::move(job));
            if (rc != Core::ERROR_NONE)
                NMLOG_WARNING("Ping '%s' to %s not started: %u", tag.c_str(), endpoint.c_str(), rc);
            else
                NMLOG_DEBUG("Ping '%s' to %s (%s, count %u, timeout %u s) queued", tag.c_str(), endpoint.c_str(),
                            ipversion.c_str(), count, timeout);
            return rc;
        }

        uint32_t NetworkManagerImplementation::submitTrace(const string& ipversion, const string& endpoint,
                                                           const uint32_t nqueries, const string& guid,
                                                           const Notify notify, TraceDone done, Dropped dropped)
        {
            if ((ipversion != "IPv4" && ipversion != "IPv6") || !Diagnostics::IsValidEndpoint(endpoint))
            {
                NMLOG_WARNING("Invalid arguments: ipversion=%s, endpoint of %zu bytes rejected",
                              ipversion.c_str(), endpoint.size());
                return Core::ERROR_BAD_REQUEST;
            }

            const bool ipv6 = (ipversion == "IPv6");
            Diagnostics::Engine::Job job;
            job.argv = Diagnostics::TraceArgs(ipv6, nqueries, endpoint);
            job.tag = DiagnosticsTag(guid);
            job.deadline = Diagnostics::TraceDeadline(nqueries);
            job.notify = notify;
            job.onDone = [endpoint, done](const Diagnostics::ProcessResult& result) {
                if (result.timedOut)
                {
                    done(Core::ERROR_TIMEDOUT, string());
                    return;
                }
                NMLOG_DEBUG("Trace to %s finished, output: %s", endpoint.c_str(), result.output.c_str());
                done(Core::ERROR_NONE, result.output);
            };
            job.onDrop = std::move(dropped);

            const string tag = job.tag;
            const uint32_t rc = m_diagnostics->Submit(Diagnostics::Engine::Kind::TRACE, std::move(job));
            if (rc != Core::ERROR_NONE)
                NMLOG_WARNING("Trace '%s' to %s not started: %u", tag.c_str(), endpoint.c_str(), rc);
            else
                NMLOG_DEBUG("Trace '%s' to %s (%s, %u queries) queued", tag.c_str(), endpoint.c_str(),
                            ipversion.c_str(), nqueries);
            return rc;
        }

        // The asynchronous entry points: return as soon as the request is queued, so this COM-RPC dispatch
        // thread (the implementation's only one) is free for other INetworkManager calls. The result arrives later
        // through callback->Completed(), on the engine's notifier thread.
        uint32_t NetworkManagerImplementation::PingAsync(const string ipversion, const string endpoint,
                                                         const uint32_t noOfRequest, const uint16_t timeOutInSeconds,
                                                         const string guid, IPingCallback* callback)
        {
            LOG_ENTRY_FUNCTION();
            if (callback == nullptr)
                return Core::ERROR_BAD_REQUEST;

            // The engine holds a reference until it has delivered the result or stopped without one. The caller
            // keeps its own reference only until PingAsync returns.
            callback->AddRef();
            // Completed() is a COM-RPC call back into the caller's process; the reference is released after it.
            auto deliver = [callback](const uint32_t result, const PingResult& ping) {
                callback->Completed(result, ping);
                callback->Release();
            };
            // Engine stopped first: release without Completed(); the caller sees its callback destroyed.
            auto drop = [callback]() { callback->Release(); };

            const uint32_t rc = submitPing(ipversion, endpoint, noOfRequest, timeOutInSeconds, guid,
                                           Notify::DISPATCHED, deliver, drop);
            if (rc != Core::ERROR_NONE)
                callback->Release();
            return rc;
        }

        uint32_t NetworkManagerImplementation::TraceAsync(const string ipversion, const string endpoint,
                                                          const uint32_t noOfRequest, const string guid,
                                                          ITraceCallback* callback)
        {
            LOG_ENTRY_FUNCTION();
            if (callback == nullptr)
                return Core::ERROR_BAD_REQUEST;

            // Same reference handling as PingAsync.
            callback->AddRef();
            auto deliver = [callback](const uint32_t result, const string& output) {
                callback->Completed(result, output);
                callback->Release();
            };
            auto drop = [callback]() { callback->Release(); };

            const uint32_t rc = submitTrace(ipversion, endpoint, noOfRequest, guid, Notify::DISPATCHED, deliver, drop);
            if (rc != Core::ERROR_NONE)
                callback->Release();
            return rc;
        }

        namespace {
            // Wait state of one deprecated synchronous Ping/Trace. Shared with the engine's callbacks, so it stays
            // valid even if the engine finishes with the request after the caller returned.
            template <typename RESULT>
            struct SyncResult {
                std::mutex lock;
                std::condition_variable signal;
                bool done = false;
                uint32_t result = Core::ERROR_UNAVAILABLE;
                RESULT value{};

                void Set(const uint32_t rc, const RESULT& completed)
                {
                    std::lock_guard<std::mutex> guard(lock);
                    done = true;
                    result = rc;
                    value = completed;
                    signal.notify_all();
                }
                uint32_t Wait(RESULT& completed)
                {
                    std::unique_lock<std::mutex> guard(lock);
                    signal.wait(guard, [this] { return done; });
                    completed = value;
                    return result;
                }
            };
        }

        // Deprecated synchronous Ping/Trace: same engine, but this COM-RPC dispatch thread waits for the result.
        // Notify::INLINE: the lane worker sets the result itself, so this works even while the notifier thread is
        // busy in a callback (for example a Completed() that calls this method).
        uint32_t NetworkManagerImplementation::Ping (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t noOfRequest /* @in */, const uint16_t timeOutInSeconds /* @in */, const string guid /* @in */, string& response /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            auto sync = std::make_shared<SyncResult<PingResult>>();
            auto deliver = [sync](const uint32_t result, const PingResult& ping) { sync->Set(result, ping); };
            auto drop = [sync]() { sync->Set(Core::ERROR_UNAVAILABLE, PingResult{}); };

            uint32_t rc = submitPing(ipversion, endpoint, noOfRequest, timeOutInSeconds, guid, Notify::INLINE, deliver,
                                     drop);
            if (rc != Core::ERROR_NONE)
                return rc;

            PingResult ping{};
            rc = sync->Wait(ping);
            if (rc == Core::ERROR_NONE)
                Diagnostics::PingJson(ping, endpoint).ToString(response);
            return rc;
        }

        uint32_t NetworkManagerImplementation::Trace (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t noOfRequest /* @in */, const string guid /* @in */, string& response /* @out */)
        {
            LOG_ENTRY_FUNCTION();
            auto sync = std::make_shared<SyncResult<string>>();
            auto deliver = [sync](const uint32_t result, const string& output) { sync->Set(result, output); };
            auto drop = [sync]() { sync->Set(Core::ERROR_UNAVAILABLE, string()); };

            uint32_t rc = submitTrace(ipversion, endpoint, noOfRequest, guid, Notify::INLINE, deliver, drop);
            if (rc != Core::ERROR_NONE)
                return rc;

            string output;
            rc = sync->Wait(output);
            if (rc == Core::ERROR_NONE)
                Diagnostics::TraceJson(output, endpoint).ToString(response);
            return rc;
        }

        void NetworkManagerImplementation::SetDiagnosticsRunner(std::shared_ptr<Diagnostics::IProcessRunner> runner)
        {
            m_diagnostics.reset();
            m_diagnostics.reset(new Diagnostics::Engine(std::move(runner)));
        }

        void NetworkManagerImplementation::filterScanResults(JsonArray &ssids,
                                                            const std::vector<std::string>& filterSsidslist,
                                                            const std::vector<std::string>& filterFrequencies)
        {
            LOG_ENTRY_FUNCTION();
            JsonArray result;
            double filterFreq = 0.0;
            std::unordered_set<std::string> scanForSsidsSet(filterSsidslist.begin(), filterSsidslist.end());

            // If neither SSID list nor frequency is provided, exit
            if (filterSsidslist.empty() && filterFrequencies.empty())
            {
                NMLOG_DEBUG("Neither SSID nor Frequency is provided. Exiting function.");
                return;
            }

            for (int i = 0; i < ssids.Length(); i++)
            {
                JsonObject object = ssids[i].Object();
                string ssid = object["ssid"].String();
                string frequency = object["frequency"].String();

                double frequencyValue = std::stod(frequency);
                bool ssidMatches = scanForSsidsSet.empty() || scanForSsidsSet.find(ssid) != scanForSsidsSet.end();
                bool freqMatches = filterFrequencies.empty();
                if (!freqMatches)
                {
                    for (const auto& selectedFrequency : filterFrequencies)
                    {
                        if (selectedFrequency == "ALL")
                        {
                            freqMatches = true;
                            break;
                        }
                        else
                        {
                            filterFreq = std::stod(selectedFrequency);
                            if (filterFreq == frequencyValue)
                            {
                                freqMatches = true;
                                break;
                            }
                        }
                    }
                }

                if (ssidMatches && freqMatches)
                    result.Add(object);
            }
            ssids = std::move(result);
            NMLOG_DEBUG("After filtering, found %d SSIDs.", ssids.Length());
        }

        // WiFi Specific Methods
        /* @brief Initiate a WIFI Scan; This is Async method and returns the scan results as Event */
        uint32_t NetworkManagerImplementation::GetSupportedSecurityModes(ISecurityModeIterator*& security /* @out */) const
        {
            LOG_ENTRY_FUNCTION();
            std::vector<WIFISecurityModeInfo> modeInfo {
                                                            {WIFI_SECURITY_NONE,     "NONE"},
                                                            {WIFI_SECURITY_WPA_PSK,  "WPA_PSK"},
                                                            {WIFI_SECURITY_SAE,      "SAE"},
                                                            {WIFI_SECURITY_EAP,      "EAP"},
                                                        };

            using Implementation = RPC::IteratorType<Exchange::INetworkManager::ISecurityModeIterator>;
            security = Core::Service<Implementation>::Create<Exchange::INetworkManager::ISecurityModeIterator>(modeInfo);
            if (security == nullptr) {
                return Core::ERROR_GENERAL;
            }
            return Core::ERROR_NONE;
        }


        void NetworkManagerImplementation::enqueueEvent(NMPublishEvents event, EventDataVariant&& data)
        {
            LOG_ENTRY_FUNCTION();
            if (m_eventThreadStop.load(std::memory_order_relaxed))
            {
                NMLOG_WARNING("Dropping event %d because event thread is stopping", event);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_eventMutex);
                m_eventQueue.push({event, std::move(data)});
                NMLOG_DEBUG("Event %d queued, queue size: %zu", event, m_eventQueue.size());
            }
            m_eventCondVar.notify_one();
        }

        void NetworkManagerImplementation::eventThreadFunction()
        {
            NMLOG_INFO("Event thread started");
            
            while (!m_eventThreadStop.load()) {
                std::unique_lock<std::mutex> lock(m_eventMutex);
                
                // Wait for events or stop signal
                m_eventCondVar.wait(lock, [this] { 
                    return !m_eventQueue.empty() || m_eventThreadStop.load(); 
                });
                
                // Process all queued events
                while (!m_eventQueue.empty() && !m_eventThreadStop.load()) {
                    EventData eventData = std::move(m_eventQueue.front());
                    m_eventQueue.pop();
                    
                    // Unlock while processing to avoid blocking new events
                    lock.unlock();
                    
                    NMLOG_DEBUG("Processing event %d from queue", eventData.event);
                    dispatchEvent(eventData.event, eventData.data);
                    
                    lock.lock();
                }
            }
            
            NMLOG_INFO("Event thread exiting");
        }

        void NetworkManagerImplementation::dispatchEvent(NMPublishEvents event, const EventDataVariant& data)
        {
            LOG_ENTRY_FUNCTION();
            std::list<Exchange::INetworkManager::INotification*> callbacks;
            /*
             * Avoid holding _notificationLock while notifying subscribers: callbacks can be slow and may
             * call back into NetworkManager, risking deadlock. Take a snapshot of callbacks with an
             * extra reference, then release each reference after the invocation.
             */
            _notificationLock.Lock();
            for (auto* tmpCB : _notificationCallbacks) {
                tmpCB->AddRef();
                callbacks.push_back(tmpCB);
            }
            _notificationLock.Unlock();

            switch(event)
            {
                case NM_ON_INTERFACESTATE_CHANGE:
                {
                    NMLOG_INFO("Publishing onInterfaceStateChange Event");
                    const auto& eventData = std::get<InterfaceStateChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onInterfaceStateChange(eventData.state, eventData.interface);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_ACTIVEINTERFACE_CHANGE:
                {
                    NMLOG_INFO("Publishing onActiveInterfaceChange Event");
                    const auto& eventData = std::get<ActiveInterfaceChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onActiveInterfaceChange(eventData.prevActiveInterface, eventData.currentActiveInterface);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_IPADDRESS_CHANGE:
                {
                    NMLOG_INFO("Publishing onIPAddressChange Event");
                    const auto& eventData = std::get<IPAddressChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onIPAddressChange(eventData.interface, eventData.ipversion, eventData.ipaddress, eventData.status);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_INTERNETSTATUS_CHANGE:
                {
                    NMLOG_INFO("Publishing onInternetStatusChange Event");
                    const auto& eventData = std::get<InternetStatusChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onInternetStatusChange(eventData.prevState, eventData.currState, eventData.interface, eventData.reason);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_AVAILABLESSIDS:
                {
                    NMLOG_INFO("Publishing onAvailableSSIDs Event");
                    const auto& eventData = std::get<AvailableSSIDsData>(data);
                    for (const auto callback : callbacks) {
                        callback->onAvailableSSIDs(eventData.jsonResult);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_WIFISTATE_CHANGE:
                {
                    NMLOG_INFO("Publishing onWiFiStateChange Event");
                    const auto& eventData = std::get<WiFiStateChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onWiFiStateChange(eventData.state, eventData.ssid);
                        callback->Release();
                    }
                }
                break;
                case NM_ON_WIFISIGNALQUALITY_CHANGE:
                {
                    NMLOG_INFO("Publishing onWiFiSignalQualityChange Event");
                    const auto& eventData = std::get<WiFiSignalQualityChangeData>(data);
                    for (const auto callback : callbacks) {
                        callback->onWiFiSignalQualityChange(eventData.ssid, eventData.strength, eventData.noise, eventData.snr, eventData.quality);
                        callback->Release();
                    }
                }
                break;
                default:
                {
                    for (const auto callback : callbacks) {
                        callback->Release();
                    }
                }
                break;
            }
        }

        void NetworkManagerImplementation::ReportInterfaceStateChange(const Exchange::INetworkManager::InterfaceState state, const string interface)
        {
            LOG_ENTRY_FUNCTION();
            if(Exchange::INetworkManager::INTERFACE_LINK_DOWN == state || Exchange::INetworkManager::INTERFACE_REMOVED == state)
            {
                if(interface == "eth0")
                {
#if defined(NM_BACKEND_GDBUS) || defined(NM_BACKEND_RDK)
                    m_ethIPv4Address = {};
                    m_ethIPv6Address = {};
#endif
                    m_ethConnected.store(false);
                    setDefaultInterface("wlan0"); // If WiFi is connected, make it the default interface
                    // As default interface is changed to wlan0, switch connectivity monitor to initial check
                    if(!m_useConnectivityCheckMgr)
                        connectivityMonitor.switchToInitialCheck();
                }
                else if(interface == "wlan0")
                {
#if defined(NM_BACKEND_GDBUS) || defined(NM_BACKEND_RDK)
                    m_wlanIPv4Address = {};
                    m_wlanIPv6Address = {};
#endif
                    m_wlanConnected.store(false);
                    bool triggerConnectivityCheck;
                    if(m_ethConnected.load())
                        setDefaultInterface("eth0"); // If Ethernet is connected, make it the default interface
                    triggerConnectivityCheck = (getDefaultInterface() == interface);
                    if(triggerConnectivityCheck)
                    {
                        // When WiFi is disconnected while Ethernet is connected, we don't need to trigger connectivity monitor.
                        // For WiFi-only state and WiFi disconnected, we should trigger connectivity monitor.
                        if(!m_useConnectivityCheckMgr)
                            connectivityMonitor.switchToInitialCheck();
                    }
                }
            }

            /* Only the Ethernet connection status is changing here. The WiFi status is updated in the WiFi state callback. */
            if(Exchange::INetworkManager::INTERFACE_LINK_UP == state)
            {
                if(interface == "eth0")
                {
                    m_ethConnected.store(true);
                    m_ethEnabled.store(true);
                }
                else if(interface == "wlan0")
                {
                    m_wlanConnected.store(true);
                    m_wlanEnabled.store(true);
                }
                // connectivityMonitor.switchToInitialCheck();
                // FIXME : Availability of interface does not mean that it has internet connection, so not triggering connectivity monitor check here.
            }

            if(Exchange::INetworkManager::INTERFACE_ADDED == state)
            {
                if(interface == "eth0")
                    m_ethEnabled.store(true);
                else if(interface == "wlan0")
                    m_wlanEnabled.store(true);
            }

            {
                InterfaceStateChangeData eventData{state, interface};
                NMLOG_INFO("Posting onInterfaceChange %s - %u", interface.c_str(), (unsigned)state);
                enqueueEvent(NM_ON_INTERFACESTATE_CHANGE, std::move(eventData));
            }
            return;
        }

        void NetworkManagerImplementation::ReportActiveInterfaceChange(const string& prevActiveInterface, const string currentActiveinterface)
        {
            LOG_ENTRY_FUNCTION();

            if(currentActiveinterface == "eth0")
            {
                m_ethConnected.store(true);
                m_ethEnabled.store(true);
            }
            else if (currentActiveinterface == "wlan0")
            {
                m_wlanConnected.store(true);
                m_wlanEnabled.store(true);
            }

            {
                ActiveInterfaceChangeData eventData{prevActiveInterface, currentActiveinterface};
                NMLOG_INFO("Posting onActiveInterfaceChange %s", currentActiveinterface.c_str());
                enqueueEvent(NM_ON_ACTIVEINTERFACE_CHANGE, std::move(eventData));
            }
#if USE_TELEMETRY
            NMLOG_INFO("NM_INTERFACE_STATUS = Interface changed to %s", currentActiveinterface.c_str());
            logTelemetry("NM_INTERFACE_STATUS", "Interface changed to " + currentActiveinterface);
#endif 
        }

        void NetworkManagerImplementation::ReportIPAddressChange(const string interface, const string ipversion, const string ipaddress, const Exchange::INetworkManager::IPStatus status)
        {
            LOG_ENTRY_FUNCTION();
            if (Exchange::INetworkManager::IP_ACQUIRED == status) {
                // Switch the connectivity monitor to initial check
                // if ipaddress is aquired means there should be interface connected
                if(interface == "eth0")
                {
                    m_ethConnected.store(true);
                    m_ethEnabled.store(true);
                }
                else if(interface == "wlan0")
                {
                    m_wlanConnected.store(true);
                    m_wlanEnabled.store(true);
                }

                // FIXME : Availability of ip address for a given interface does not mean that its the default interface. This hardcoding will work for RDKProxy but not for Gnome.
                bool isDefaultIface;
                if (m_ethConnected.load() && m_wlanConnected.load())
                    setDefaultInterface("eth0");
                else
                    setDefaultInterface(interface);
                isDefaultIface = (getDefaultInterface() == interface);

                if(isDefaultIface) {
                    // As default interface is connected, switch connectivity monitor to initial check any way
                    if(!m_useConnectivityCheckMgr)
                        connectivityMonitor.switchToInitialCheck();
                }
                else
                    NMLOG_DEBUG("No need to trigger connectivity monitor interface is %s", interface.c_str());
            }

            {
                IPAddressChangeData eventData{interface, ipversion, ipaddress, status};
                NMLOG_INFO("Posting onIPAddressChange %s: %s %s %s", (Exchange::INetworkManager::IP_ACQUIRED == status) ? "IP acquired" : "IP lost",
                                                                     interface.c_str(), ipversion.c_str(), ipaddress.c_str());
                enqueueEvent(NM_ON_IPADDRESS_CHANGE, std::move(eventData));
            }
        }

        void NetworkManagerImplementation::ReportRouteChange(const string& interface, const string& ipversion)
        {
            string iface = interface;
            Exchange::INetworkManager::IPAddress settings{};
            if (GetIPSettings(iface, ipversion, settings) != Core::ERROR_NONE) {
                return;
            }
            ReportRouteChange(interface, ipversion, settings);
        }

        void NetworkManagerImplementation::ReportRouteChange(const string& interface, const string& ipversion, const Exchange::INetworkManager::IPAddress& settings)
        {
            if (settings.ipaddress.empty() || settings.gateway.empty() || settings.primarydns.empty()) {
                return;
            }

            /* Snapshot the callbacks with an extra reference and invoke them outside
             * _notificationLock; see dispatchEvent for the rationale. */
            std::list<Exchange::INetworkManager::INotification*> callbacks;
            _notificationLock.Lock();
            for (auto* tmpCB : _notificationCallbacks) {
                tmpCB->AddRef();
                callbacks.push_back(tmpCB);
            }
            _notificationLock.Unlock();

            NMLOG_INFO("Posting onRouteChange %s %s ip=%s gw=%s dns=%s",
                interface.c_str(), ipversion.c_str(), settings.ipaddress.c_str(),
                settings.gateway.c_str(), settings.primarydns.c_str());
            for (const auto callback : callbacks) {
                callback->onRouteChange(interface, ipversion, settings.ipaddress,
                                        settings.gateway, settings.primarydns);
                callback->Release();
            }
        }

        void NetworkManagerImplementation::ReportInternetStatusChange(const Exchange::INetworkManager::InternetStatus prevState, const Exchange::INetworkManager::InternetStatus currState, const string& interface, const string& reason)
        {
            LOG_ENTRY_FUNCTION();
#if USE_TELEMETRY
            // Log error only when ethernet is up and there's no internet
            if(currState == Exchange::INetworkManager::INTERNET_NOT_AVAILABLE &&
               m_ethConnected.load() &&
               interface == "eth0" &&
               prevState != Exchange::INetworkManager::INTERNET_NOT_AVAILABLE)
            {
                NMLOG_INFO("NM_ETHERNET_CONNECTIVITY = Ethernet connectivity failed");
                logTelemetry("NM_ETHERNET_CONNECTIVITY", "Ethernet connectivity failed");
            }
#endif
            {
                string noInternetReason = (currState == Exchange::INetworkManager::INTERNET_NOT_AVAILABLE) ? reason : string();
                InternetStatusChangeData eventData{prevState, currState, interface, std::move(noInternetReason)};
                NMLOG_INFO("Posting onInternetStatusChange with current state as %u", (unsigned)currState);
                enqueueEvent(NM_ON_INTERNETSTATUS_CHANGE, std::move(eventData));
            }

#if USE_TELEMETRY
            string stateStr = Core::EnumerateType<Exchange::INetworkManager::InternetStatus>(currState).Data();
            NMLOG_INFO("NM_INTERNET_STATUS = %s", stateStr.c_str());
            logTelemetry("NM_INTERNET_STATUS", stateStr);
#endif
        }

        void NetworkManagerImplementation::OnDelegatedInternetStatusChange(const Exchange::INetworkManager::InternetStatus currState, const string& reason)
        {
            LOG_ENTRY_FUNCTION();

#ifdef USE_CONNECTIVITYCHECKMGR
            if (!m_useConnectivityCheckMgr) {
                NMLOG_DEBUG("Ignoring delegated internet-status event because delegation is disabled");
                return;
            }

            Exchange::INetworkManager::InternetStatus prevState = Exchange::INetworkManager::INTERNET_UNKNOWN;
            {
                std::lock_guard<std::mutex> lock(m_bridgedStatusMutex);
                if (m_hasBridgedInternetStatus && m_lastBridgedInternetStatus == currState) {
                    NMLOG_DEBUG("Skipping duplicate delegated internet-status event state=%u", static_cast<unsigned>(currState));
                    return;
                }
                if (m_hasBridgedInternetStatus) {
                    prevState = m_lastBridgedInternetStatus;
                }
                m_lastBridgedInternetStatus = currState;
                m_hasBridgedInternetStatus = true;
            }

            const string activeInterface = getDefaultInterface();
            NMLOG_INFO("Bridging ConnectivityCheckMgr internet-status event prev=%u curr=%u iface=%s",
                       static_cast<unsigned>(prevState), static_cast<unsigned>(currState), activeInterface.c_str());
            ReportInternetStatusChange(prevState, currState, activeInterface, reason);
#else
            (void)currState;
            (void)reason;
#endif
        }

        int32_t NetworkManagerImplementation::logSSIDs(Logging level, const JsonArray &ssids)
        {
            LOG_ENTRY_FUNCTION();
            Logging inLevel;
            GetLogLevel(inLevel);
            if (level > inLevel)
                return ssids.Length();

            printf ("{\n"); fflush(stdout);
            for (int i = 0; i < ssids.Length(); i++)
            {
                JsonObject ssid = ssids[i].Object();
                string json;
                ssid.ToString(json);
                printf("\t%s\n", json.c_str()); fflush(stdout);
            }
            printf("}\n"); fflush(stdout);
            return ssids.Length();
        }

        void NetworkManagerImplementation::ReportAvailableSSIDs(const JsonArray &arrayofWiFiScanResults)
        {
            LOG_ENTRY_FUNCTION();
            string jsonOfWiFiScanResults;
            string jsonOfFilterScanResults;
            JsonArray filterResult = arrayofWiFiScanResults;

            arrayofWiFiScanResults.ToString(jsonOfWiFiScanResults);
            NMLOG_DEBUG("Discovered %d SSIDs before filtering as,", filterResult.Length());
            logSSIDs(LOG_LEVEL_DEBUG, filterResult);

            // Snapshot filter vectors under lock, then release before calling filterScanResults
            // to ensure exception-safety (std::stod can throw).
            std::vector<std::string> ssidsSnapshot;
            std::vector<std::string> frequenciesSnapshot;
            m_filterVectorsLock.Lock();
            ssidsSnapshot = m_filterSsidslist;
            frequenciesSnapshot = m_filterFrequencies;
            m_filterVectorsLock.Unlock();

            // Call filterScanResults outside the lock with snapshots (exception-safe)
            filterScanResults(filterResult, ssidsSnapshot, frequenciesSnapshot);
            filterResult.ToString(jsonOfFilterScanResults);

            NMLOG_INFO("Posting onAvailableSSIDs event with %d SSIDs as,", filterResult.Length());
            logSSIDs(LOG_LEVEL_INFO, filterResult);

            {
                AvailableSSIDsData eventData{std::move(jsonOfFilterScanResults)};
                enqueueEvent(NM_ON_AVAILABLESSIDS, std::move(eventData));
            }
        }

        void NetworkManagerImplementation::startWiFiSignalQualityMonitor(int interval)
        {
            LOG_ENTRY_FUNCTION();
            if (m_isRunning.load()) {
                NMLOG_INFO("WiFiSignalQualityMonitor Thread is already running.");
                return;
            }
            try {
                m_isRunning.store(true);
                m_monitorThread = std::thread(&NetworkManagerImplementation::monitorThreadFunction, this, interval);
                NMLOG_INFO("monitorThreadFunction thread creation successful");
            } catch (const std::exception& err) {
                NMLOG_INFO("monitorThreadFunction thread creation failed: %s", err.what());
            }
        }

        void NetworkManagerImplementation::stopWiFiSignalQualityMonitor()
        {
            LOG_ENTRY_FUNCTION();
            if (!m_isRunning.load())
                return; // No thread to stop

            {
                std::lock_guard<std::mutex> lock(m_condVariableMutex);
                m_stopThread.store(true);
            }
            m_condVariable.notify_one();

            if (m_monitorThread.joinable()) {
                m_monitorThread.join();
            }
            m_isRunning.store(false);
        }

        /* The below implementation of GetWiFiSignalQuality is a temporary mitigation. Need to be revisited */
        uint32_t NetworkManagerImplementation::GetWiFiSignalQuality(string& ssid /* @out */, int& strength /* @out */, int& noise /* @out */, int& snr /* @out */, WiFiSignalQuality& quality /* @out */)
        {
            std::string key{}, value{}, bssid{}, band{};
            char buff[512] = {'\0'};
            FILE *fp = NULL;

            /* Get BSSID and SSID from wpa_cli status */
            fp = popen(SSID_COMMAND, "r");
            if (!fp)
            {
                NMLOG_ERROR("Failed in getting output from command %s", SSID_COMMAND);
                return Core::ERROR_GENERAL;
            }

            while ((!feof(fp)) && (fgets(buff, sizeof (buff), fp) != NULL))
            {
                std::istringstream mystream(buff);
                if(std::getline(std::getline(mystream, key, '=') >> std::ws, value))
                {
                    if (key == "ssid") {
                        ssid = value;
                    }
                    else if (key == "bssid") {
                        bssid = value;
                    }
                    if (!ssid.empty() && !bssid.empty())
                        break;
                }
            }
            pclose(fp);

            /* If BSSID is empty, WiFi is disconnected */
            if (bssid.empty()) {
                NMLOG_WARNING("WiFi is disconnected (BSSID is empty)");
                quality = WiFiSignalQuality::WIFI_SIGNAL_DISCONNECTED;
                ssid = "";
                strength = 0;
                noise = 0;
                snr = 0;
                return Core::ERROR_NONE;
            }

            /*Get real-time signal data from wpa_cli signal_poll */
            fp = popen(SIGNAL_POLL_COMMAND, "r");
            if (!fp)
            {
                NMLOG_ERROR("Failed in getting output from command %s", SIGNAL_POLL_COMMAND);
                return Core::ERROR_GENERAL;
            }

            // Collect raw values during parsing
            std::string linkSpeed, rssiValue, noiseValue, avgRssiValue, freqValue;
            while ((!feof(fp)) && (fgets(buff, sizeof (buff), fp) != NULL))
            {
                std::istringstream mystream(buff);
                if(std::getline(std::getline(mystream, key, '=') >> std::ws, value))
                {
                    if (key == "RSSI") {
                        rssiValue = value;
                    }
                    else if (key == "NOISE") {
                        noiseValue = value;
                    }
                    else if (key == "AVG_RSSI") {
                        avgRssiValue = value;
                    }
                    else if (key == "FREQUENCY")
                    {
                        freqValue = value;
                    }
                    else if (key == "LINKSPEED")
                    {
                        linkSpeed = value;
                    }
                }
            }
            pclose(fp);

            // Helper to safely convert string to int
            auto toInt = [](const std::string& str, int defaultVal = 0) -> int {
                return str.empty() ? defaultVal : std::stoi(str);
            };

            // Perform conversions - use RSSI if available, otherwise fallback to AVG_RSSI
            strength = toInt(!rssiValue.empty() ? rssiValue : avgRssiValue, 0);
            noise = toInt(noiseValue, 0);

            // Determine band from frequency
            if (!freqValue.empty()) {
                int freq = std::stoi(freqValue);
                band = (freq >= 2400 && freq < 5000) ? "2.4GHz" :
                       (freq >= 5000 && freq < 6000) ? "5GHz" :
                       (freq >= 6000) ? "6GHz" : "not known";
            }

            int16_t readRssi = strength;
            int16_t readNoise = noise;

            /* Check the RSSI is within range between -10 and -100 dbm*/
            if (readRssi >= 0 || readRssi < -100) {
                NMLOG_WARNING("Received RSSI (%d dBm) is out of valid range (-10 to -100 dBm); Resetting to default", readRssi);
                if (readRssi >= 0) {
                    readRssi = -10;
                }
                else if (readRssi < -100) {
                    readRssi = -100;
                }
            }

            /* Check the Noise is within range between 0 and -96 dbm*/
            if((readNoise >= 0) || (readNoise < DEFAULT_NOISE))
            {
                NMLOG_DEBUG("Received Noise (%d) from wifi driver is not valid; so clamping it", readNoise);
                if (readNoise >= 0) {
                    readNoise = 0;
                    noise = 0;
                }
                else if (readNoise < DEFAULT_NOISE) {
                    readNoise = DEFAULT_NOISE;
                    noise = DEFAULT_NOISE;
                }
            }

            /*Calculate SNR = RSSI - Noise */
            int16_t calculatedSnr = readRssi - readNoise;
            snr = calculatedSnr;

            /* mapping rssi value when the SNR value is not proper */
            if(!(calculatedSnr > 0 && calculatedSnr <= MAX_SNR_VALUE))
            {
                NMLOG_WARNING("calculated SNR (%d) is not valid; Lets map with RSSI (%d)", calculatedSnr, strength);
                calculatedSnr = strength;
                /* Take the absolute value */
                calculatedSnr = (calculatedSnr < 0) ? -calculatedSnr : calculatedSnr;

                snr = calculatedSnr;
            }

            NMLOG_INFO("SSID:%s, BSSID:%s, Band:%s, RSSI:%d, Noise:%d, SNR:%d", ssid.c_str(), bssid.c_str(), band.c_str(), strength, noise, snr);
            NMLOG_INFO("bssid=%s,ssid=%s,rssi=%d,phyrate=%s,noise=%d,Band=%s", bssid.c_str(), ssid.c_str(), strength, linkSpeed.c_str(), noise, band.c_str());

            if (calculatedSnr == 0)
            {
                quality = WiFiSignalQuality::WIFI_SIGNAL_DISCONNECTED;
                strength = 0;
            }
            else if (calculatedSnr > 0 && calculatedSnr < NM_WIFI_SNR_THRESHOLD_FAIR)
            {
                quality = WiFiSignalQuality::WIFI_SIGNAL_WEAK;
            }
            else if (calculatedSnr >= NM_WIFI_SNR_THRESHOLD_FAIR && calculatedSnr < NM_WIFI_SNR_THRESHOLD_GOOD)
            {
                quality = WiFiSignalQuality::WIFI_SIGNAL_FAIR;
            }
            else if (calculatedSnr >= NM_WIFI_SNR_THRESHOLD_GOOD && calculatedSnr < NM_WIFI_SNR_THRESHOLD_EXCELLENT)
            {
                quality = WiFiSignalQuality::WIFI_SIGNAL_GOOD;
            }
            else
            {
                quality = WiFiSignalQuality::WIFI_SIGNAL_EXCELLENT;
            }

            return Core::ERROR_NONE;
        }

        void NetworkManagerImplementation::processMonitor(uint16_t interval)
        {
            LOG_ENTRY_FUNCTION();
            pid_t pid = getpid();

            string path = "/proc/";
            path += std::to_string(pid);
            path += "/statm";
            const uint32_t pageSize = getpagesize();

            do
            {
                int fd;
                char buffer[128] = "";
                int processSize = 0;
                int processRSS = 0;
                int processShare = 0;

                if ((fd = open(path.c_str(), O_RDONLY)) >= 0)
                {
                    ssize_t readAmount = 0;
                    if ((readAmount = read(fd, buffer, sizeof(buffer))) > 0)
                    {
                        ssize_t nulIndex = std::min(readAmount, static_cast<ssize_t>(sizeof(buffer) - 1));
                        buffer[nulIndex] = '\0';
                        sscanf(buffer, "%d %d %d", &processSize, &processRSS, &processShare);

                        /* Update the sizes */
                        processSize  *= pageSize;
                        processRSS   *= pageSize;
                        processShare *= pageSize;

                        /* Convert to KB */
                        processSize  >>= 10;
                        processRSS   >>= 10;
                        processShare >>= 10;
                    }
                    close(fd);
                    NMLOG_INFO("VSS = %d KB   RSS = %d KB", processSize, processRSS);
                }

                std::unique_lock<std::mutex> lock(m_processMonMutex);
                // Wait for the specified interval or until notified to stop
                if (m_processMonCondVar.wait_for(lock, std::chrono::seconds(interval), [this](){ return m_processMonThreadStop.load(); }))
                {
                    NMLOG_INFO("Received stop signal");
                }
            } while (!m_processMonThreadStop.load());

            return;
        }

        void NetworkManagerImplementation::monitorThreadFunction(int interval)
        {
            LOG_ENTRY_FUNCTION();
            static Exchange::INetworkManager::WiFiSignalQuality oldSignalQuality = Exchange::INetworkManager::WIFI_SIGNAL_DISCONNECTED;
            NMLOG_INFO("WiFiSignalQualityMonitor thread started ! (%d)", interval);
            while (true)
            {
                std::string ssid{};
                int strength = 0;
                int noise = 0;
                int snr = 0;
                Exchange::INetworkManager::WiFiSignalQuality newSignalQuality;

                GetWiFiSignalQuality(ssid, strength, noise, snr, newSignalQuality);

                if (oldSignalQuality != newSignalQuality) {
                    oldSignalQuality = newSignalQuality;
                    NetworkManagerImplementation::ReportWiFiSignalQualityChange(ssid, strength, noise, snr, newSignalQuality);
                }

                if (newSignalQuality == Exchange::INetworkManager::WIFI_SIGNAL_DISCONNECTED) {
                    NMLOG_WARNING("WiFiSignalQualityChanged to disconnect - WiFiSignalQualityMonitor exiting");
                    break; // Exit the loop
                }

                std::unique_lock<std::mutex> lock(m_condVariableMutex);
                // Wait for the specified interval or until notified to stop
                if (m_condVariable.wait_for(lock, std::chrono::seconds(interval), [this](){ return m_stopThread.load(); }))
                {
                    NMLOG_INFO("WiFiSignalQualityMonitor received stop signal or timed out");
                    break;
                }
            }
            m_stopThread.store(false);
        }

        void NetworkManagerImplementation::ReportWiFiStateChange(const Exchange::INetworkManager::WiFiState state, const string& ssid)
        {
            LOG_ENTRY_FUNCTION();

            std::string reportSSID;

            /* start signal strength monitor when wifi connected */
            if(INetworkManager::WiFiState::WIFI_STATE_CONNECTED == state)
            {
                m_wlanConnected.store(true);
                if(!ssid.empty())
                {
                    setLastConnectedSSID(ssid);
                    reportSSID = ssid;
                }
                else
                {
                    reportSSID = getLastConnectedSSID();
                }
                startWiFiSignalQualityMonitor(DEFAULT_WIFI_SIGNAL_TEST_INTERVAL_SEC);
            }
            else
            {
                stopWiFiSignalQualityMonitor();
                m_wlanConnected.store(false); /* Any other state is considered as WiFi not connected. */

                if(INetworkManager::WiFiState::WIFI_STATE_DISCONNECTED == state)
                    reportSSID = getLastConnectedSSID(); /* previously connected SSID, or empty */
                else
                    reportSSID = ssid;                /* SSID currently being attempted */
            }

            NMLOG_INFO("Posting onWiFiStateChange (%d) ssid: %s", state, reportSSID.c_str());
#if USE_TELEMETRY
            string stateStr = Core::EnumerateType<Exchange::INetworkManager::WiFiState>(state).Data();
            NMLOG_INFO("NM_WIFI_STATUS = %s", stateStr.c_str());
            logTelemetry("NM_WIFI_STATUS", stateStr);
#endif
            {
                WiFiStateChangeData eventData{state, std::move(reportSSID)};
                enqueueEvent(NM_ON_WIFISTATE_CHANGE, std::move(eventData));
            }
        }

        void NetworkManagerImplementation::ReportWiFiSignalQualityChange(const string& ssid, const int strength, const int noise, const int snr, const Exchange::INetworkManager::WiFiSignalQuality quality)
        {
            LOG_ENTRY_FUNCTION();
            {
                WiFiSignalQualityChangeData eventData{ssid, strength, noise, snr, quality};
                NMLOG_INFO("Posting onWiFiSignalQualityChange %d", strength);
                enqueueEvent(NM_ON_WIFISIGNALQUALITY_CHANGE, std::move(eventData));
            }
        }

        void NetworkManagerImplementation::logTelemetry(const std::string& eventName, const std::string& message)
        {
            LOG_ENTRY_FUNCTION();
#if USE_TELEMETRY
            T2ERROR t2error = t2_event_s(eventName.c_str(), const_cast<char*>(message.c_str()));
            if (t2error != T2ERROR_SUCCESS) {
                NMLOG_ERROR("t2_event_s(\"%s\", \"%s\") failed with error %d",
                        eventName.c_str(), message.c_str(), t2error);
            }
#endif
        }

        void NetworkManagerImplementation::OnPowerModePreChange(
            const Exchange::IPowerManager::PowerState currentState,
            const Exchange::IPowerManager::PowerState newState,
            std::function<void()> sendAck)
        {
            LOG_ENTRY_FUNCTION();
            // Called from NetworkManagerPowerClient's power thread.
            NMLOG_DEBUG("OnPowerModePreChange: current=%d new=%d",
                       static_cast<int>(currentState), static_cast<int>(newState));

            using PowerState = Exchange::IPowerManager::PowerState;

            if (newState == PowerState::POWER_STATE_STANDBY_DEEP_SLEEP)
            {
                if (m_wlanEnabled.load() && m_wlanConnected.load())
                {
                    NMLOG_INFO("OnPowerModePreChange: going to DeepSleep — disconnecting WiFi");

                    uint32_t rcWifiDown = WiFiDisconnect();
                    if (rcWifiDown == Core::ERROR_NONE)
                    {
                        m_wlanDisconnectedForSleep.store(true);
                    }
                    else
                    {
                        NMLOG_ERROR("OnPowerModePreChange: WiFiDisconnect failed (rc=%u), will not reconnect on wakeup", rcWifiDown);
                    }
                }
                else
                {
                    NMLOG_DEBUG("OnPowerModePreChange: going to DeepSleep — WiFi not connected, skipping disconnect");
                }
#ifdef ENABLE_ETHERNET_CONNECTION_HANDLING
                if (m_ethEnabled.load() && m_ethConnected.load())
                {
                    NMLOG_INFO("OnPowerModePreChange: going to DeepSleep — deactivating Ethernet");

                    uint32_t rcEthDown = EthernetDeactivate();
                    if (rcEthDown == Core::ERROR_NONE)
                    {
                        m_ethDisconnectedForSleep.store(true);
                    }
                    else
                    {
                        NMLOG_ERROR("OnPowerModePreChange: EthernetDeactivate failed (rc=%u), will not activate on wakeup", rcEthDown);
                    }
                }
                else
                {
                    NMLOG_DEBUG("OnPowerModePreChange: going to DeepSleep — Ethernet not activated, skipping deactivate");
                }
#endif
            }
            else if (currentState == PowerState::POWER_STATE_STANDBY_DEEP_SLEEP)
            {
                if (m_wlanDisconnectedForSleep.load())
                {
                    const std::string lastConnectedSSID = getLastConnectedSSID();
                    if (!lastConnectedSSID.empty())
                    {
                        NMLOG_INFO("OnPowerModePreChange: waking from DeepSleep — reconnecting to '%s'", lastConnectedSSID.c_str());
                        uint32_t rcWifiUp = ConnectToKnownSSID(lastConnectedSSID);
                        if (rcWifiUp == Core::ERROR_NONE)
                        {
                            m_wlanDisconnectedForSleep.store(false);
                        }
                        else
                        {
                            NMLOG_ERROR("OnPowerModePreChange: ConnectToKnownSSID failed (rc=%u)", rcWifiUp);
                        }
                    }
                    else
                    {
                        NMLOG_INFO("OnPowerModePreChange: waking from DeepSleep — no last SSID, skipping reconnect");
                    }
                }
                else
                {
                    NMLOG_INFO("OnPowerModePreChange: waking from DeepSleep — WiFi was not connected or was already down before sleep, skipping reconnect");
                }
                // DeepSleep wake (Network Standby OFF): re-verify connectivity so internet status is re-published.
                if(!m_useConnectivityCheckMgr)
                {
                    connectivityMonitor.switchToInitialCheck();
                }
            }
            sendAck();
        }

        void NetworkManagerImplementation::OnPowerModeChanged(
            const Exchange::IPowerManager::PowerState currentState,
            const Exchange::IPowerManager::PowerState newState)
        {
            LOG_ENTRY_FUNCTION();
            NMLOG_INFO("OnPowerModeChanged: current=%d new=%d",
                       static_cast<int>(currentState), static_cast<int>(newState));
            if (currentState == Exchange::IPowerManager::PowerState::POWER_STATE_STANDBY_DEEP_SLEEP) {

                if (m_wlanEnabled.load() && m_wlanConnected.load())
                {
                    NMLOG_INFO("OnPowerModeChanged: waking from DeepSleep, requesting DHCP lease on wlan0");
                    if (ReacquireDHCPLease("wlan0") != Core::ERROR_NONE)
                    {
                        NMLOG_ERROR("OnPowerModeChanged: ReacquireDHCPLease(wlan0) failed");
                    }
                }
                if (m_ethEnabled.load() && m_ethConnected.load())
                {
                    NMLOG_INFO("OnPowerModeChanged: waking from DeepSleep, requesting DHCP lease on eth0");
                    if (ReacquireDHCPLease("eth0") != Core::ERROR_NONE)
                    {
                        NMLOG_ERROR("OnPowerModeChanged: ReacquireDHCPLease(eth0) failed");
                    }
                }
                // DeepSleep → Standby wake (Network Standby ON): re-verify connectivity so internet status is re-published.
                if(!m_useConnectivityCheckMgr)
                {
                    connectivityMonitor.switchToInitialCheck();
                }
            }
        }

        bool isIPv4LinkLocal(const std::string& addr)
        {
            struct in_addr sa{};
            return inet_pton(AF_INET, addr.c_str(), &sa) == 1 &&
                   (ntohl(sa.s_addr) & 0xffff0000u) == 0xa9fe0000u;
        }

        bool isIPv6LinkLocal(const std::string& addr)
        {
            struct in6_addr sa6{};
            return inet_pton(AF_INET6, addr.c_str(), &sa6) == 1 &&
                   sa6.s6_addr[0] == 0xfe && (sa6.s6_addr[1] & 0xc0) == 0x80;
        }

        bool isIPv6ULA(const std::string& addr)
        {
            struct in6_addr sa6{};
            return inet_pton(AF_INET6, addr.c_str(), &sa6) == 1 &&
                   (sa6.s6_addr[0] & 0xfe) == 0xfc;
        }

        /* Parse a MAC string into 6 bytes.  Accepts both "AA:BB:CC:DD:EE:FF" and "aabbccddeeff". */
        static bool parseMac(const std::string& mac, uint8_t out[6])
        {
            unsigned int b[6];
            if (mac.size() >= 17 &&
                sscanf(mac.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x",
                       &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6)
            {
                for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(b[i]);
                return true;
            }
            if (mac.size() >= 12 &&
                sscanf(mac.c_str(), "%02x%02x%02x%02x%02x%02x",
                       &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6)
            {
                for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(b[i]);
                return true;
            }
            return false;
        }

        bool isIPv6MacBased(const std::string& ipv6Addr, const std::string& macAddr)
        {
            struct in6_addr sa6{};
            uint8_t mac[6];
            if (inet_pton(AF_INET6, ipv6Addr.c_str(), &sa6) != 1 || !parseMac(macAddr, mac))
                return false;

            /* Build 8-byte EUI-64 identifier from 6-byte MAC:
               mac[0..2] | ff:fe | mac[3..5], then flip the U/L bit (bit 1) of byte 0. */
            uint8_t eui64[8];
            eui64[0] = mac[0] ^ 0x02;   // flip Universal/Local bit
            eui64[1] = mac[1];
            eui64[2] = mac[2];
            eui64[3] = 0xff;
            eui64[4] = 0xfe;
            eui64[5] = mac[3];
            eui64[6] = mac[4];
            eui64[7] = mac[5];

            /* Compare against the interface-ID (last 8 bytes) of the IPv6 address. */
            if (memcmp(&sa6.s6_addr[8], eui64, 8) == 0)
            {
                NMLOG_DEBUG("MAC %s based global v6 address %s", macAddr.c_str(), ipv6Addr.c_str());
                return true;
            }
            return false;
        }

        bool NetworkManagerImplementation::lookupIpCache(
            const std::string& iface, const std::string& ipFamily,
            Exchange::INetworkManager::IPAddress& out) const
        {
            std::lock_guard<std::mutex> lock(m_ipCacheMutex);
            auto it = m_ipCacheMap.find({iface, ipFamily});
            if (it != m_ipCacheMap.end() && it->second.valid) {
                out = it->second.toIPAddress();
                out.ipversion = ipFamily;
                return true;
            }
            return false;
        }

        std::set<std::string> NetworkManagerImplementation::swapIpCache(
            const std::string& iface, const std::string& ipFamily,
            IpFamilyCache&& newCache)
        {
            std::set<std::string> oldKeys;
            std::lock_guard<std::mutex> lock(m_ipCacheMutex);
            IpFamilyCache& cache = m_ipCacheMap[{iface, ipFamily}];
            for (const auto& kv : cache.globalAddresses)
                oldKeys.insert(kv.first);
            cache = std::move(newCache);
            return oldKeys;
        }

        Exchange::INetworkManager::IPAddress IpFamilyCache::toIPAddress() const
        {
            LOG_ENTRY_FUNCTION();
            Exchange::INetworkManager::IPAddress addr{};
            /* Detect IP version from any available address. */
            bool isIPv6 = false;
            {
                const std::string* sample = nullptr;
                if (!globalAddresses.empty())
                    sample = &globalAddresses.begin()->first;
                else if (!uniqueLocalAddresses.empty())
                    sample = &(*uniqueLocalAddresses.begin());
                else if (!linkLocalAddresses.empty())
                    sample = &(*linkLocalAddresses.begin());
                if (sample) {
                    struct in6_addr sa6{};
                    isIPv6 = (inet_pton(AF_INET6, sample->c_str(), &sa6) == 1);
                }
            }
            addr.ipversion    = isIPv6 ? "IPv6" : "IPv4";
            addr.autoconfig   = autoconfig;
            addr.dhcpserver   = dhcpserver;
            addr.ula          = uniqueLocalAddresses.empty() ? "" : *uniqueLocalAddresses.begin();
            addr.gateway      = gateway;
            addr.primarydns   = primarydns;
            addr.secondarydns = secondarydns;
            /* Prefer non-MAC-based global; fall back to MAC-based if all are MAC-based. */
            const std::string* bestGlobal = nullptr;
            uint32_t bestPrefix = 0;
            const std::string* fallbackMac = nullptr;
            uint32_t fallbackMacPrefix = 0;
            for (const auto& kv : globalAddresses) {
                if (kv.second.type == ADDR_GLOBAL) {
                    bestGlobal = &kv.first;
                    bestPrefix = kv.second.prefix;
                    break;
                }
                if (!fallbackMac) {
                    fallbackMac = &kv.first;
                    fallbackMacPrefix = kv.second.prefix;
                }
            }
            if (bestGlobal) {
                addr.ipaddress = *bestGlobal;
                addr.prefix    = bestPrefix;
            } else if (fallbackMac) {
                addr.ipaddress = *fallbackMac;
                addr.prefix    = fallbackMacPrefix;
            }
            return addr;
        }
    }
}
