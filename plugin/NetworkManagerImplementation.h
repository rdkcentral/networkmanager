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

#pragma once


#include "Module.h"
#include <iostream>
#include <net/if.h>
#include <arpa/inet.h>
#include <linux/rtnetlink.h>
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <queue>
#include <variant>

using namespace std;

#include "INetworkManager.h"
#include "NetworkManagerLogger.h"
#include "NetworkManagerConnectivity.h"
#ifdef USE_CONNECTIVITYCHECKMGR
#include "NetworkManagerConnectivityClient.h"
#endif
#include "NetworkManagerStunClient.h"
#include "NetworkManagerPowerClient.h"
#include "NetworkManagerDiagnostics.h"

/* Forward declarations to avoid pulling GLib/libnm headers into this header */
typedef struct _GMainContext GMainContext;

/*
 * Receiver thermal noise + BW factor + assumed noise figure (NF) (dB)
 * for a 20MHz channel,
 * = -174dBm/Hz + 10*log10(20MHz) + 5
 * = -174 + 73 + 5 = -96dBm
 * Even if the channel width increases, the noise value will be increases by 3 dBm; (ie -93 dBm). 
 * So the minimum noise value cannot go beyond -96 dBm.
 */
#define DEFAULT_NOISE                              -96
#define MAX_SNR_VALUE                              180

#define DEFAULT_WIFI_SIGNAL_TEST_INTERVAL_SEC      60
#define NM_PROCESS_MONITOR_INTERVAL_SEC            60
#define NM_WIFI_SNR_THRESHOLD_EXCELLENT            40
#define NM_WIFI_SNR_THRESHOLD_GOOD                 25
#define NM_WIFI_SNR_THRESHOLD_FAIR                 18
#define ROUTE_METRIC_PRIORITY_HIGH                 1
#define ROUTE_METRIC_PRIORITY_LOW                  100

namespace WPEFramework
{
    namespace Plugin
    {
        /* Returns true if the given string is an IPv4 link-local address (169.254.0.0/16). */
        bool isIPv4LinkLocal(const std::string& addr);

        /* Returns true if the given string is an IPv6 link-local address (fe80::/10). */
        bool isIPv6LinkLocal(const std::string& addr);

        /* Returns true if the given string is an IPv6 Unique Local Address (ULA, fc00::/7). */
        bool isIPv6ULA(const std::string& addr);

        /* Returns true if the given global IPv6 address is derived (EUI-64) from the MAC. */
        bool isIPv6MacBased(const std::string& ipv6Addr, const std::string& macAddr);

        /* Sub-classification of global-scope addresses in the IP cache. */
        enum GlobalAddressType : uint8_t {
            ADDR_GLOBAL,            // non-MAC-based global (preferred by GetIPSettings)
            ADDR_GLOBAL_MAC_BASED,  // EUI-64 global derived from interface MAC (fallback)
        };

        struct GlobalAddressInfo {
            uint32_t          prefix;
            GlobalAddressType type;
            GlobalAddressInfo() : prefix(0), type(ADDR_GLOBAL) {}
            GlobalAddressInfo(uint32_t p, GlobalAddressType t) : prefix(p), type(t) {}
        };

        /* Per-interface, per-address-family cache populated by libnm events. */
        struct IpFamilyCache {
            bool valid = false;
            std::map<std::string, GlobalAddressInfo> globalAddresses;       // event-diffable global addresses
            std::set<std::string> linkLocalAddresses;    // fe80::/10 or 169.254.x.x — not diffed for events
            std::set<std::string> uniqueLocalAddresses;  // fc00::/7 (IPv6 only) — not diffed for events
            std::string gateway;
            std::string primarydns;
            std::string secondarydns;
            std::string dhcpserver;
            bool autoconfig = false;

            Exchange::INetworkManager::IPAddress toIPAddress() const;
            void clear() { *this = IpFamilyCache{}; }
        };

        class NetworkManagerImplementation : public Exchange::INetworkManager
                                           , public INetworkPowerCallback
        {
            class ConnectivityConf : public Core::JSON::Container {
                public:
                    ConnectivityConf& operator=(const ConnectivityConf&) = delete;

                    ConnectivityConf()
                        : Core::JSON::Container()
                        , endpoint_1(_T("http://clients3.google.com/generate_204"))
                        , endpoint_2(_T(""))
                        , endpoint_3(_T(""))
                        , endpoint_4(_T(""))
                        , endpoint_5(_T(""))
                        , ConnectivityCheckInterval(6)
                    {
                        Add(_T("endpoint_1"), &endpoint_1);
                        Add(_T("endpoint_2"), &endpoint_2);
                        Add(_T("endpoint_3"), &endpoint_3);
                        Add(_T("endpoint_4"), &endpoint_4);
                        Add(_T("endpoint_5"), &endpoint_5);
                        Add(_T("interval"), &ConnectivityCheckInterval);
                    }
                    ~ConnectivityConf() override = default;

                public:
                    /* connectivity configuration */
                    Core::JSON::String endpoint_1;
                    Core::JSON::String endpoint_2;
                    Core::JSON::String endpoint_3;
                    Core::JSON::String endpoint_4;
                    Core::JSON::String endpoint_5;
                    Core::JSON::DecUInt32 ConnectivityCheckInterval;
            };

            class Stun : public Core::JSON::Container {
                    public:
                        Stun& operator=(const Stun&) = delete;

                        Stun()
                            : Core::JSON::Container()
                            , stunEndpoint(_T("stun.l.google.com"))
                            , port(19302)
                            , interval(30)
                        {
                            Add(_T("endpoint"), &stunEndpoint);
                            Add(_T("port"), &port);
                            Add(_T("interval"), &interval);
                        }
                        ~Stun() override = default;

                    public:
                        /* stun configuration */
                        Core::JSON::String stunEndpoint;
                        Core::JSON::DecUInt32 port;
                        Core::JSON::DecUInt32 interval;
            };

            class WiFiConfig : public Core::JSON::Container
            {
                public:
                    Core::JSON::String ssid;
                    Core::JSON::String password;
                    Core::JSON::DecUInt8 security;

                    WiFiConfig() : Core::JSON::Container()
                    {
                        Add(_T("ssid"), &ssid);
                        Add(_T("password"), &password);
                        Add(_T("security"), &security);
                    }

                    ~WiFiConfig() override = default;
                    WiFiConfig& operator=(const WiFiConfig&) = delete;
            };

            class Configuration : public Core::JSON::Container {
            private:
                Configuration(const Configuration&);
                Configuration& operator=(const Configuration&);

            public:
                Configuration()
                    : Core::JSON::Container()
                    {
                        Add(_T("connectivity"), &connectivityConf);
                        Add(_T("stun"), &stun);
                        Add(_T("loglevel"), &loglevel);
                    }
                ~Configuration() override = default;

            public:
                ConnectivityConf connectivityConf;
                Stun stun;
                Core::JSON::DecUInt32 loglevel;
            };

            enum NMPublishEvents {
                NM_ON_INTERFACESTATE_CHANGE = 0,
                NM_ON_ACTIVEINTERFACE_CHANGE,
                NM_ON_IPADDRESS_CHANGE,
                NM_ON_INTERNETSTATUS_CHANGE,
                NM_ON_AVAILABLESSIDS,
                NM_ON_WIFISTATE_CHANGE,
                NM_ON_WIFISIGNALQUALITY_CHANGE
            };

            // Typed event data structures
            struct InterfaceStateChangeData {
                Exchange::INetworkManager::InterfaceState state;
                string interface;
            };

            struct ActiveInterfaceChangeData {
                string prevActiveInterface;
                string currentActiveInterface;
            };

            struct IPAddressChangeData {
                string interface;
                string ipversion;
                string ipaddress;
                Exchange::INetworkManager::IPStatus status;
            };

            struct InternetStatusChangeData {
                Exchange::INetworkManager::InternetStatus prevState;
                Exchange::INetworkManager::InternetStatus currState;
                string interface;
                string reason;
            };

            struct AvailableSSIDsData {
                string jsonResult;  // Pre-serialized JSON string
            };

            struct WiFiStateChangeData {
                Exchange::INetworkManager::WiFiState state;
                string ssid;
            };

            struct WiFiSignalQualityChangeData {
                string ssid;
                int strength;
                int noise;
                int snr;
                Exchange::INetworkManager::WiFiSignalQuality quality;
            };

            using EventDataVariant = std::variant<
                std::monostate,
                InterfaceStateChangeData,
                ActiveInterfaceChangeData,
                IPAddressChangeData,
                InternetStatusChangeData,
                AvailableSSIDsData,
                WiFiStateChangeData,
                WiFiSignalQualityChangeData
            >;

            struct EventData {
                NMPublishEvents event;
                EventDataVariant data;
            };

            public:
                NetworkManagerImplementation();
                ~NetworkManagerImplementation() override;

                // Do not allow copy/move constructors
                NetworkManagerImplementation(const NetworkManagerImplementation &) = delete;
                NetworkManagerImplementation &operator=(const NetworkManagerImplementation &) = delete;

                BEGIN_INTERFACE_MAP(NetworkManagerImplementation)
                INTERFACE_ENTRY(Exchange::INetworkManager)
                END_INTERFACE_MAP

                // Handle Notification registration/removal
                uint32_t Register(INetworkManager::INotification *notification) override;
                uint32_t Unregister(INetworkManager::INotification *notification) override;

            public:
                // Below Control APIs will work with RDK or GNome NW.
                /* @brief Get all the Available Interfaces */
                uint32_t GetAvailableInterfaces (IInterfaceDetailsIterator*& interfaces/* @out */) override;

                /* @brief Get the active Interface used for external world communication */
                uint32_t GetPrimaryInterface (string& interface /* @out */, InterfaceType& type /* @out */) override;

                /* @brief Enable/Disable the given interface */
                uint32_t SetInterfaceState(const string& interface/* @in */, const bool isEnabled/* @in */) override;
                /* @brief Get the state of given interface */
                uint32_t GetInterfaceState(const string& interface/* @in */, bool& isEnabled/* @out */) override;

                /* @brief Get IP Address Of the Interface */
                uint32_t GetIPSettings(string& interface /* @inout */, const string& ipversion /* @in */, IPAddress& address /* @out */) override;
                /* @brief Set IP Address Of the Interface */
                uint32_t SetIPSettings(const string& interface /* @in */, const IPAddress& address /* @in */) override;

                // WiFi Specific Methods
                /* @brief Initiate a WIFI Scan; This is Async method and returns the scan results as Event */
                uint32_t StartWiFiScan(IStringIterator* const frequencies /* @in */, IStringIterator* const ssids/* @in */) override;
                uint32_t StopWiFiScan(void) override;

                uint32_t GetKnownSSIDs(IStringIterator*& ssids /* @out */) override;
                uint32_t AddToKnownSSIDs(const WiFiConnectTo& ssid /* @in */) override;
                uint32_t RemoveKnownSSID(const string& ssid /* @in */) override;
                uint32_t ConnectToKnownSSID(const string& ssid /* @in */) override;

                uint32_t WiFiConnect(const WiFiConnectTo& ssid /* @in */) override;
                uint32_t WiFiDisconnect(void) override;
                uint32_t EthernetDeactivate(void);
                uint32_t ReacquireDHCPLease(const string& iface);
                uint32_t GetConnectedSSID(WiFiSSIDInfo&  ssidInfo /* @out */) override;

                uint32_t StartWPS(const WiFiWPS& method /* @in */, const string& wps_pin /* @in */) override;
                uint32_t StopWPS(void) override;
                uint32_t GetWifiState(WiFiState &state) override;
                uint32_t GetWiFiSignalQuality(string& ssid /* @out */, int& strength /* @out */, int& noise /* @out */, int& snr /* @out */, WiFiSignalQuality& quality /* @out */) override;

                uint32_t SetStunEndpoint (const string& endpoint /* @in */, const uint32_t port /* @in */, const uint32_t bindTimeout /* @in */, const uint32_t cacheTimeout /* @in */) override;
                uint32_t GetStunEndpoint (string &endpoint /* @out */, uint32_t& port /* @out */, uint32_t& bindTimeout /* @out */, uint32_t& cacheTimeout /* @out */) const override;

                /* @brief Get ConnectivityTest Endpoints */
                uint32_t GetConnectivityTestEndpoints(IStringIterator*& endpoints/* @out */) const override;
                /* @brief Set ConnectivityTest Endpoints */
                uint32_t SetConnectivityTestEndpoints(IStringIterator* const endpoints /* @in */) override;

                /* @brief Get Internet Connectivty Status */ 
                uint32_t IsConnectedToInternet(string &ipversion /* @inout */, string &interface /* @inout */, InternetStatus &result /* @out */, string& reason /* @out */) override;
                /* @brief Get Authentication URL if the device is behind Captive Portal */
                uint32_t GetCaptivePortalURI(string &endpoints/* @out */) const override;

                /* @brief Get the Public IP used for external world communication */
                uint32_t GetPublicIP (string& interface /* @inout */, string &ipversion /* @inout */,  string& ipaddress /* @out */) override;

                /* @brief Run ping and return the result. Deprecated: use PingAsync. */
                uint32_t Ping (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t noOfRequest /* @in */, const uint16_t timeOutInSeconds /* @in */, const string guid /* @in */, string& response /* @out */) override;

                /* @brief Run traceroute and return the result. Deprecated: use TraceAsync. */
                uint32_t Trace (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t noOfRequest /* @in */, const string guid /* @in */, string& response /* @out */) override;

                uint32_t PingAsync(const string ipversion, const string endpoint, const uint32_t noOfRequest,
                                   const uint16_t timeOutInSeconds, const string guid,
                                   IPingCallback* callback) override;
                uint32_t TraceAsync(const string ipversion, const string endpoint, const uint32_t noOfRequest,
                                    const string guid, ITraceCallback* callback) override;

                // Test seam: replaces the engine so tests can supply canned process output.
                void SetDiagnosticsRunner(std::shared_ptr<Diagnostics::IProcessRunner> runner);

                uint32_t GetSupportedSecurityModes(ISecurityModeIterator*& security /* @out */) const override;

                /* @brief Set the dhcp hostname */
                uint32_t SetHostname(const string& hostname /* @in */) override;

                /* @brief Set the network manager plugin log level */
                uint32_t SetLogLevel(const Logging& level /* @in */) override;
                uint32_t GetLogLevel(Logging& level /* @out */) override;

                /* @brief configure network manager plugin */
                uint32_t Configure(const string configLine) override;

                /* Events */
                void ReportInterfaceStateChange(const Exchange::INetworkManager::InterfaceState state, const string interface);
                void ReportActiveInterfaceChange(const string& prevActiveInterface, const string currentActiveinterface);
                void ReportIPAddressChange(const string interface, const string ipversion, const string ipaddress, const Exchange::INetworkManager::IPStatus status);
                void ReportRouteChange(const string& interface, const string& ipversion);
                void ReportRouteChange(const string& interface, const string& ipversion, const Exchange::INetworkManager::IPAddress& settings);
                void ReportInternetStatusChange(const Exchange::INetworkManager::InternetStatus prevState, const Exchange::INetworkManager::InternetStatus currState, const string& interface, const string& reason = string());
                void OnDelegatedInternetStatusChange(const Exchange::INetworkManager::InternetStatus currState, const string& reason = string());
                void ReportAvailableSSIDs(const JsonArray &arrayofWiFiScanResults);
                void ReportWiFiStateChange(const Exchange::INetworkManager::WiFiState state, const string& ssid);
                void ReportWiFiSignalQualityChange(const string& ssid, const int strength, const int noise, const int snr, const Exchange::INetworkManager::WiFiSignalQuality quality);
                void logTelemetry(const std::string& eventName, const std::string& message);

                // INetworkPowerCallback overrides
                void OnPowerModePreChange(const Exchange::IPowerManager::PowerState currentState,
                                          const Exchange::IPowerManager::PowerState newState,
                                          std::function<void()> sendAck) override;
                void OnPowerModeChanged(const Exchange::IPowerManager::PowerState currentState,
                                        const Exchange::IPowerManager::PowerState newState) override;

            private:
                void platform_init(void);
                void platform_deinit(void);
                void platform_logging(const NetworkManagerLogger::LogLevel& level);
                /* Resolve whether connectivity is delegated to ConnectivityCheckMgr:
                 * RFC flag Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ConnectivityCheckMgr.Enable
                 * (when USE_CONNECTIVITYCHECKMGR is built in) takes precedence, then the config-line
                 * fallback key, then default false (built-in monitor). */
                bool resolveConnectivityCheckMgrEnabled(const Configuration& config) const;
                void getInitialConnectionState(void);
                // Validate a Ping/Trace request and queue it in the diagnostics engine (shared by PingAsync/TraceAsync
                // and the deprecated sync Ping/Trace). Returns at once; ERROR_BAD_REQUEST, ERROR_INPROGRESS (lane
                // full) or ERROR_UNAVAILABLE (engine stopped) mean nothing was queued and neither callback will run.
                // Otherwise the request ends with exactly one call: done with its result, or dropped if the engine
                // stops first. notify says which engine thread makes that call. guid only names the request in logs.
                using PingDone = std::function<void(const uint32_t result, const PingResult& ping)>;
                using TraceDone = std::function<void(const uint32_t result, const string& output)>;
                using Dropped = std::function<void()>;
                using Notify = Diagnostics::Engine::Notify;
                uint32_t submitPing(const string& ipversion, const string& endpoint, const uint32_t count,
                                    const uint16_t timeout, const string& guid, const Notify notify, PingDone done,
                                    Dropped dropped);
                uint32_t submitTrace(const string& ipversion, const string& endpoint, const uint32_t nqueries,
                                     const string& guid, const Notify notify, TraceDone done, Dropped dropped);
                void threadEventRegistration(bool iarmInit, bool iarmConnect);
                void filterScanResults(JsonArray &ssids, const std::vector<std::string>& filterSsidslist, const std::vector<std::string>& filterFrequencies);
                void startWiFiSignalQualityMonitor(int interval);
                void stopWiFiSignalQualityMonitor();
                void monitorThreadFunction(int interval);
                int32_t logSSIDs(Logging level, const JsonArray &ssids);
                void processMonitor(uint16_t interval);
                void eventThreadFunction();
                void enqueueEvent(NMPublishEvents event, EventDataVariant&& data);
                void dispatchEvent(NMPublishEvents event, const EventDataVariant& data);

            private:
                std::list<Exchange::INetworkManager::INotification *> _notificationCallbacks;
                Core::CriticalSection _notificationLock;
                Core::CriticalSection m_filterVectorsLock;
                string m_publicIP;
                stun::client stunClient;
                string m_stunEndpoint;
                uint16_t m_stunPort;
                uint16_t m_stunBindTimeout;
                uint16_t m_stunCacheTimeout;
                std::thread m_registrationThread;
                std::vector<std::string> m_filterFrequencies;
                std::vector<std::string> m_filterSsidslist;
                std::thread m_monitorThread;

                std::thread m_processMonThread;
                std::mutex m_processMonMutex;
                std::atomic<bool> m_processMonThreadStop{false};
                std::condition_variable m_processMonCondVar;

                std::thread m_eventThread;
                std::queue<EventData> m_eventQueue;
                std::mutex m_eventMutex;
                std::condition_variable m_eventCondVar;
                std::atomic<bool> m_eventThreadStop{false};

                std::atomic<bool> m_isRunning{false};
                std::atomic<bool> m_stopThread{false};
                std::mutex m_condVariableMutex;
                std::condition_variable m_condVariable;
                std::unique_ptr<NetworkManagerPowerClient> m_powerClient;
                std::unique_ptr<Diagnostics::Engine> m_diagnostics;
            public:
#if defined(NM_BACKEND_GDBUS) || defined(NM_BACKEND_RDK)
                IPAddress m_ethIPv4Address;
                IPAddress m_wlanIPv4Address;
                IPAddress m_ethIPv6Address;
                IPAddress m_wlanIPv6Address;
#endif
                bool lookupIpCache(const std::string& iface, const std::string& ipFamily,
                                   Exchange::INetworkManager::IPAddress& out) const;
                std::set<std::string> swapIpCache(const std::string& iface,
                                                  const std::string& ipFamily,
                                                  IpFamilyCache&& newCache);

                std::atomic<bool> m_ethConnected;
                std::atomic<bool> m_wlanConnected;
                std::atomic<bool> m_ethEnabled;
                std::atomic<bool> m_wlanEnabled;
                std::atomic<bool> m_ethDisconnectedForSleep;
                std::atomic<bool> m_wlanDisconnectedForSleep;
                GMainContext *m_nmContext{nullptr};     /* isolated context for per-call NMClient creation */
                /* Runtime connectivity backend selection (replaces the old
                 * USE_CONNECTIVITY_CHECK_MGR compile-time macro). When
                 * m_useConnectivityCheckMgr is true, connectivity queries are
                 * delegated to ConnectivityCheckMgr via connectivityClient;
                 * otherwise the built-in connectivityMonitor is used. */
                bool m_useConnectivityCheckMgr {false};
                mutable ConnectivityMonitor connectivityMonitor;
#ifdef USE_CONNECTIVITYCHECKMGR
                mutable std::unique_ptr<NetworkManagerConnectivityClient> connectivityClient;
#endif
                std::mutex m_bridgedStatusMutex;
                Exchange::INetworkManager::InternetStatus m_lastBridgedInternetStatus {Exchange::INetworkManager::INTERNET_UNKNOWN};
                bool m_hasBridgedInternetStatus {false};

                string getDefaultInterface() const
                {
                    std::lock_guard<std::mutex> lock(m_defaultInterfaceMutex);
                    return m_defaultInterface;
                }

                void setDefaultInterface(const string& iface)
                {
                    std::lock_guard<std::mutex> lock(m_defaultInterfaceMutex);
                    m_defaultInterface = iface;
                }

                void setLastConnectedSSID(const std::string& ssid)
                {
                    std::lock_guard<std::mutex> lock(m_lastConnectedSSIDMutex);
                    m_lastConnectedSSID = ssid;
                }

                std::string getLastConnectedSSID() const
                {
                    std::lock_guard<std::mutex> lock(m_lastConnectedSSIDMutex);
                    return m_lastConnectedSSID;
                }

            private:
                string m_defaultInterface;
                mutable std::mutex m_defaultInterfaceMutex;
                std::string m_lastConnectedSSID;
                mutable std::mutex m_lastConnectedSSIDMutex;
                std::map<std::pair<std::string, std::string>, IpFamilyCache> m_ipCacheMap;
                mutable std::mutex m_ipCacheMutex;
        };
    }
}
