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

#include "NetworkManager.h"
#include "INetworkManager.h"
#include "NetworkManagerJsonEnum.h"
#include "NetworkManagerDiagnosticsReply.h"

#include <chrono>
#include <utility>

#define LOG_INPARAM() { string json; parameters.ToString(json); NMLOG_INFO("params=%s", json.c_str() ); }
#define LOG_OUTPARAM() { string json; response.ToString(json); NMLOG_INFO("response=%s", json.c_str() ); }

#define returnJson(rc) \
    { \
        if (Core::ERROR_NONE == rc)                 \
            response["success"] = true;             \
        else                                        \
            response["success"] = false;            \
        LOG_OUTPARAM();                             \
        return Core::ERROR_NONE;                    \
    }


using namespace NetworkManagerLogger;

namespace WPEFramework
{
    namespace Plugin
    {
        /**
         * Hook up all our JSON RPC methods
         *
         * Each method definition comprises of:
         *  * Input parameters
         *  * Output parameters
         *  * Method name
         *  * Function that implements that method
         */
        void NetworkManager::RegisterAllMethods()
        {
            Register("GetLogLevel",                       &NetworkManager::GetLogLevel, this);
            Register("SetLogLevel",                       &NetworkManager::SetLogLevel, this);
            Register("GetAvailableInterfaces",            &NetworkManager::GetAvailableInterfaces, this);
            Register("GetPrimaryInterface",               &NetworkManager::GetPrimaryInterface, this);
            Register("SetInterfaceState",                 &NetworkManager::SetInterfaceState, this);
            Register("GetInterfaceState",                 &NetworkManager::GetInterfaceState, this);
            Register("GetIPSettings",                     &NetworkManager::GetIPSettings, this);
            Register("SetIPSettings",                     &NetworkManager::SetIPSettings, this);
            Register("GetStunEndpoint",                   &NetworkManager::GetStunEndpoint, this);
            Register("SetStunEndpoint",                   &NetworkManager::SetStunEndpoint, this);
            Register("GetConnectivityTestEndpoints",      &NetworkManager::GetConnectivityTestEndpoints, this);
            Register("SetConnectivityTestEndpoints",      &NetworkManager::SetConnectivityTestEndpoints, this);
            Register("IsConnectedToInternet",             &NetworkManager::IsConnectedToInternet, this);
            Register("GetCaptivePortalURI",               &NetworkManager::GetCaptivePortalURI, this);
            Register("GetPublicIP",                       &NetworkManager::GetPublicIP, this);
            Register("Ping", Core::JSONRPC::InvokeFunction(
                [this](const Core::JSONRPC::Context& context, const string&, const string& parameters, string& response) { return Ping(context, parameters, response); }));
            Register("Trace", Core::JSONRPC::InvokeFunction(
                [this](const Core::JSONRPC::Context& context, const string&, const string& parameters, string& response) { return Trace(context, parameters, response); }));
            Register("SetHostname",                       &NetworkManager::SetHostname, this);
            Register("StartWiFiScan",                     &NetworkManager::StartWiFiScan, this);
            Register("StopWiFiScan",                      &NetworkManager::StopWiFiScan, this);
            Register("GetKnownSSIDs",                     &NetworkManager::GetKnownSSIDs, this);
            Register("AddToKnownSSIDs",                   &NetworkManager::AddToKnownSSIDs, this);
            Register("RemoveKnownSSID",                   &NetworkManager::RemoveKnownSSID, this);
            Register("ConnectToKnownSSID",                &NetworkManager::ConnectToKnownSSID, this);
            Register("WiFiConnect",                       &NetworkManager::WiFiConnect, this);
            Register("WiFiDisconnect",                    &NetworkManager::WiFiDisconnect, this);
            Register("GetConnectedSSID",                  &NetworkManager::GetConnectedSSID, this);
            Register("StartWPS",                          &NetworkManager::StartWPS, this);
            Register("StopWPS",                           &NetworkManager::StopWPS, this);
            Register("GetWifiState",                      &NetworkManager::GetWifiState, this);
            Register("GetWiFiSignalQuality",              &NetworkManager::GetWiFiSignalQuality, this);
            Register("GetSupportedSecurityModes",         &NetworkManager::GetSupportedSecurityModes, this);
        }

        /**
         * Unregister all our JSON-RPC methods
         */
        void NetworkManager::UnregisterAllMethods()
        {
            Unregister("SetLogLevel");
            Unregister("GetAvailableInterfaces");
            Unregister("GetPrimaryInterface");
            Unregister("SetInterfaceState");
            Unregister("GetInterfaceState");
            Unregister("GetIPSettings");
            Unregister("SetIPSettings");
            Unregister("GetStunEndpoint");
            Unregister("SetStunEndpoint");
            Unregister("GetConnectivityTestEndpoints");
            Unregister("SetConnectivityTestEndpoints");
            Unregister("IsConnectedToInternet");
            Unregister("GetCaptivePortalURI");
            Unregister("GetPublicIP");
            Unregister("Ping");
            Unregister("Trace");
            Unregister("SetHostname");
            Unregister("StartWiFiScan");
            Unregister("StopWiFiScan");
            Unregister("GetKnownSSIDs");
            Unregister("AddToKnownSSIDs");
            Unregister("RemoveKnownSSID");
            Unregister("ConnectToKnownSSID");
            Unregister("WiFiConnect");
            Unregister("WiFiDisconnect");
            Unregister("GetConnectedSSID");
            Unregister("StartWPS");
            Unregister("StopWPS");
            Unregister("GetWifiState");
            Unregister("GetWiFiSignalQuality");
            Unregister("GetSupportedSecurityModes");
        }

        uint32_t NetworkManager::SetLogLevel (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();

            uint32_t rc = Core::ERROR_GENERAL;
            LogLevel level = INFO_LEVEL;
            if (parameters.HasLabel("level"))
            {
                level = static_cast <LogLevel> (parameters["level"].Number());

                NetworkManagerLogger::SetLevel(level);

                const Exchange::INetworkManager::Logging log = static_cast <Exchange::INetworkManager::Logging> (level);
                if (_networkManager)
                    rc = _networkManager->SetLogLevel(log);
                else
                    rc = Core::ERROR_UNAVAILABLE;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::GetLogLevel (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();

            uint32_t rc = Core::ERROR_NONE;
            LogLevel level = INFO_LEVEL;
            NetworkManagerLogger::GetLevel(level);
            response["level"] = static_cast <uint8_t>(level);

            returnJson(rc);
        }

        uint32_t NetworkManager::GetAvailableInterfaces (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            Exchange::INetworkManager::IInterfaceDetailsIterator* _interfaces{};

            const auto tStart = std::chrono::steady_clock::now();

            if (_networkManager)
                rc = _networkManager->GetAvailableInterfaces(_interfaces);
            else
                rc = Core::ERROR_UNAVAILABLE;

            const auto tAfterComRpc = std::chrono::steady_clock::now();
            const long long comRpcUs = static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(tAfterComRpc - tStart).count());
            NMLOG_DEBUG("[PERF] GetAvailableInterfaces COM-RPC call took %lld us", comRpcUs);
            if (comRpcUs >= 1000000)
                NMLOG_WARNING("[PERF] GetAvailableInterfaces COM-RPC call took %lld us (>= 1s)", comRpcUs);

            if (Core::ERROR_NONE == rc)
            {
                if (_interfaces != nullptr)
                {
                    JsonArray array;
                    Exchange::INetworkManager::InterfaceDetails entry{};
                    while (_interfaces->Next(entry) == true)
                    {
                        JsonObject each;
                        Core::JSON::EnumType<Exchange::INetworkManager::InterfaceType> type{entry.type};
                        each["type"] = type.Data();
                        each["name"] = entry.name;
                        each["mac"] = entry.mac;
                        each["enabled"] = entry.enabled;
                        each["connected"] = entry.connected;

                        array.Add(JsonValue(each));
                    }

                    _interfaces->Release();
                    response["interfaces"] = array;
                }
            }

            const auto tEnd = std::chrono::steady_clock::now();
            NMLOG_DEBUG("[PERF] GetAvailableInterfaces iterator drain+serialize took %lld us, total %lld us",
                       static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(tEnd - tAfterComRpc).count()),
                       static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(tEnd - tStart).count()));

            returnJson(rc);
        }

        uint32_t NetworkManager::GetPrimaryInterface (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string interface;
            Exchange::INetworkManager::InterfaceType interfaceType = Exchange::INetworkManager::INTERFACE_TYPE_UNKNOWN;

            if (_networkManager)
                rc = _networkManager->GetPrimaryInterface(interface, interfaceType);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                Core::JSON::EnumType<Exchange::INetworkManager::InterfaceType> type{interfaceType};
                response["interface"] = interface;
                response["type"] = type.Data();
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::SetInterfaceState(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            if (parameters.HasLabel("interface") && parameters.HasLabel("enabled"))
            {
                const string interface = parameters["interface"].String();
                const bool enabled = parameters["enabled"].Boolean();

                if ("wlan0" != interface && "eth0" != interface)
                    rc = Core::ERROR_BAD_REQUEST;
                else if (_networkManager)
                    rc = _networkManager->SetInterfaceState(interface, enabled);
                else
                    rc = Core::ERROR_UNAVAILABLE;
            }
            else
                rc = Core::ERROR_BAD_REQUEST;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetInterfaceState(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            const auto tStart = std::chrono::steady_clock::now();

            if (parameters.HasLabel("interface"))
            {
                const string interface = parameters["interface"].String();
                bool enabled;

                if ("wlan0" != interface && "eth0" != interface)
                    rc = Core::ERROR_BAD_REQUEST;
                else if (_networkManager)
                    rc = _networkManager->GetInterfaceState(interface, enabled);
                else
                    rc = Core::ERROR_UNAVAILABLE;

                if (Core::ERROR_NONE == rc)
                    response["enabled"] = enabled;
            }
            else
                rc = Core::ERROR_BAD_REQUEST;

            const long long comRpcUs = static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tStart).count());
            NMLOG_DEBUG("[PERF] GetInterfaceState COM-RPC call took %lld us", comRpcUs);
            if (comRpcUs >= 1000000)
                NMLOG_WARNING("[PERF] GetInterfaceState COM-RPC call took %lld us (>= 1s)", comRpcUs);

            returnJson(rc);
        }

        uint32_t NetworkManager::GetIPSettings (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::IPAddress address{};

            string interface{};
            string ipversion{};

            if (parameters.HasLabel("interface"))
                interface = parameters["interface"].String();

            if (parameters.HasLabel("ipversion"))
                ipversion = parameters["ipversion"].String();

            if (_networkManager)
                rc = _networkManager->GetIPSettings(interface, ipversion, address);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                response["interface"]    = interface;
                response["ipversion"]    = address.ipversion;
                response["autoconfig"]   = address.autoconfig;
                if (!address.ipaddress.empty())
                {
                    response["ipaddress"]    = address.ipaddress;
                    response["prefix"]       = address.prefix;
                    response["ula"]          = address.ula;
                    response["dhcpserver"]   = address.dhcpserver;
                    response["gateway"]      = address.gateway;
                    response["primarydns"]   = address.primarydns;
                    response["secondarydns"] = address.secondarydns;
                }
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::SetIPSettings(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::IPAddress address{};

            string interface = {};

            if (!parameters.HasLabel("interface") || !parameters.HasLabel("ipversion") || !parameters.HasLabel("autoconfig"))
                rc = Core::ERROR_BAD_REQUEST;
            else
            {
                interface = parameters["interface"].String();
                address.ipversion = parameters["ipversion"].String();
                address.autoconfig = parameters["autoconfig"].Boolean();

                if (!address.autoconfig)
                {
                    address.ipaddress      = parameters["ipaddress"].String();
                    address.prefix         = parameters["prefix"].Number();
                    address.gateway        = parameters["gateway"].String();
                    address.primarydns     = parameters["primarydns"].String();
                    address.secondarydns   = parameters["secondarydns"].String();
                }

                if (_networkManager)
                    rc = _networkManager->SetIPSettings(interface, address);
                else
                    rc = Core::ERROR_UNAVAILABLE;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::GetStunEndpoint(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string endpoint;
            uint32_t port;
            uint32_t timeout;
            uint32_t cacheLifetime;

            if (_networkManager)
                rc = _networkManager->GetStunEndpoint(endpoint, port, timeout, cacheLifetime);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                response["endpoint"] = endpoint;
                response["port"] = port;
                response["timeout"] = timeout;
                response["cacheLifetime"] = cacheLifetime;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::SetStunEndpoint(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string endpoint = parameters["endpoint"].String();
            uint32_t port = parameters["port"].Number();
            uint32_t bindTimeout = parameters["timeout"].Number();
            uint32_t cacheTimeout = parameters["cacheLifetime"].Number();

            if (_networkManager)
                rc = _networkManager->SetStunEndpoint(endpoint, port, bindTimeout, cacheTimeout);
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetConnectivityTestEndpoints(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::IStringIterator* endpoints = NULL;

            if (_networkManager)
                rc = _networkManager->GetConnectivityTestEndpoints(endpoints);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                if (endpoints)
                {
                    JsonArray array;
                    string entry{};
                    while (endpoints->Next(entry) == true) { array.Add(entry); }

                    endpoints->Release();
                    response["endpoints"] = array;
                }
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::SetConnectivityTestEndpoints(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            ::WPEFramework::RPC::IIteratorType<string, RPC::ID_STRINGITERATOR>* endpointsIter{};
            JsonArray array = parameters["endpoints"].Array();

            if (0 == array.Length() || 5 < array.Length())
            {
                NMLOG_DEBUG("minimum of 1 to maximum of 5 Urls are allowed");
                returnJson(rc);
            }

            std::vector<std::string> endpoints;
            JsonArray::Iterator index(array.Elements());
            while (index.Next() == true)
            {
                if (Core::JSON::Variant::type::STRING == index.Current().Content())
                {
                    endpoints.push_back(index.Current().String().c_str());
                }
                else
                {
                    NMLOG_DEBUG("Unexpected variant type");
                    returnJson(rc);
                }
            }
            endpointsIter = (Core::Service<RPC::StringIterator>::Create<RPC::IStringIterator>(endpoints));
            if(endpointsIter == nullptr){
                returnJson(rc);
            }

            if (_networkManager)
                rc = _networkManager->SetConnectivityTestEndpoints(endpointsIter);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (endpointsIter)
                endpointsIter->Release();

            returnJson(rc);
        }

        uint32_t NetworkManager::IsConnectedToInternet(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::InternetStatus result;
            string ipversion{};
            string interface{};
            string reason{};

            if (parameters.HasLabel("ipversion"))
                ipversion = parameters["ipversion"].String();
            if (parameters.HasLabel("interface"))
                interface = parameters["interface"].String();

            if (_networkManager)
                rc = _networkManager->IsConnectedToInternet(ipversion, interface, result, reason);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                Core::JSON::EnumType<Exchange::INetworkManager::InternetStatus> status(result);
                response["ipversion"] = ipversion;
                response["interface"] = interface;
                response["connected"] = (Exchange::INetworkManager::InternetStatus::INTERNET_FULLY_CONNECTED == result
					|| (m_useConnectivityCheckMgr &&
                                            Exchange::INetworkManager::InternetStatus::INTERNET_LIMITED == result));
                response["state"] = JsonValue(status);
                response["status"] = status.Data();
                if (result == Exchange::INetworkManager::InternetStatus::INTERNET_NOT_AVAILABLE && !reason.empty())
                    response["reason"] = reason;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::GetCaptivePortalURI(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string uri;
            if (_networkManager)
                rc = _networkManager->GetCaptivePortalURI(uri);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
                response["uri"] = uri;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetPublicIP(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string interface{};
            string ipaddress{};
            string ipversion = "IPv4";
            if (parameters.HasLabel("ipversion"))
                ipversion = parameters["ipversion"].String();

            if (parameters.HasLabel("interface"))
                interface = parameters["interface"].String();

            if (_networkManager)
                rc = _networkManager->GetPublicIP(interface, ipversion, ipaddress);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                response["interface"] = interface;
                response["ipaddress"] = ipaddress;
                response["ipversion"] = ipversion;

                m_publicIPAddress = std::move(ipaddress);
                m_publicIPAddressType = std::move(ipversion);
                if (!m_publicIPAddress.empty())
                {
                    PublishToThunderAboutInternet();
                }
            }
            returnJson(rc);
        }

        void NetworkManager::PublishToThunderAboutInternet()
        {
            PluginHost::ISubSystem* subSystem = _service->SubSystems();
            if (subSystem != nullptr)
            {
                const PluginHost::ISubSystem::IInternet* internet(subSystem->Get<PluginHost::ISubSystem::IInternet>());
                if (nullptr == internet)
                {
                    NMLOG_INFO("Setting INTERNET ISubSystem");
                    subSystem->Set(PluginHost::ISubSystem::INTERNET, this);
                }

                subSystem->Release();
            }
            else
            {
                NMLOG_ERROR("Failed to get ISubSystem interface");
            }
        }

        // Failure replies; successful results are built by the Diagnostics::PingReply/TraceReply adapters.
        // Ping and Trace reply later (see DeferredReply.h): the handler hands the request to the implementation's
        // diagnostics engine and returns at once, without holding this WPEFramework thread or the implementation's
        // COM-RPC dispatch thread while ping/traceroute runs. The result comes back through a Diagnostics::PingReply
        // or TraceReply callback, which builds the JSON-RPC result; the failure shapers below build every error
        // reply (start failure, timeout, implementation gone, plugin deactivated).

        static uint32_t PingFailure(const uint32_t rc, string& reply)
        {
            JsonObject response;
            LOG_OUTPARAM();
            reply.clear();
            return rc;
        }

        static uint32_t TraceFailure(const uint32_t rc, string& reply)
        {
            JsonObject response;
            response["success"] = false;
            LOG_OUTPARAM();
            // Queue full: a JSON-RPC error lets callers tell overload apart from a failed trace and retry.
            if (Core::ERROR_INPROGRESS == rc)
            {
                reply.clear();
                return rc;
            }
            response.ToString(reply);
            return Core::ERROR_NONE;
        }

        static void LogPingResult(JsonObject& response)
        {
            LOG_OUTPARAM();
        }

        static void AddTraceSuccess(JsonObject& response)
        {
            response["success"] = true;
            LOG_OUTPARAM();
        }

        uint32_t NetworkManager::Ping(const Core::JSONRPC::Context& context, const string& params, string& result)
        {
            JsonObject parameters;
            parameters.FromString(params);
            LOG_INPARAM();
            if (!parameters.HasLabel("endpoint"))
                return PingFailure(Core::ERROR_GENERAL, result);
            if (_networkManager == nullptr)
                return PingFailure(Core::ERROR_UNAVAILABLE, result);

            string guid{};
            string ipversion{"IPv4"};
            uint32_t noOfRequest = 1;
            uint16_t timeOutInSeconds = 1;
            const string endpoint = parameters["endpoint"].String();

            if (parameters.HasLabel("ipversion"))
                ipversion = parameters["ipversion"].String();

            if (parameters.HasLabel("count"))
                noOfRequest  = parameters["count"].Number();

            if (parameters.HasLabel("timeout"))
                timeOutInSeconds  = parameters["timeout"].Number();

            if (parameters.HasLabel("guid"))
                guid = parameters["guid"].String();

            NMLOG_DEBUG("Ping from channel %u id %u, guid '%s'", context.ChannelId(), context.Sequence(),
                        guid.c_str());
            // The starter runs inside Invoke(): it wraps the pending reply in a callback object, hands that to the
            // implementation and drops its own reference, so from then on only the implementation holds it.
            return _deferredReplies->Invoke(context,
                [&](DeferredReply::PendingReply&& reply) {
                    using Callback = Exchange::INetworkManager::IPingCallback;
                    Callback* callback = Core::Service<Diagnostics::PingReply>::Create<Callback>(
                        std::move(reply), endpoint, LogPingResult);
                    const uint32_t rc = _networkManager->PingAsync(ipversion, endpoint, noOfRequest,
                                                                   timeOutInSeconds, guid, callback);
                    callback->Release();
                    return rc;
                },
                PingFailure, result);
        }

        uint32_t NetworkManager::Trace(const Core::JSONRPC::Context& context, const string& params, string& result)
        {
            JsonObject parameters;
            parameters.FromString(params);
            LOG_INPARAM();
            if (!parameters.HasLabel("endpoint"))
                return TraceFailure(Core::ERROR_GENERAL, result);
            if (_networkManager == nullptr)
                return TraceFailure(Core::ERROR_UNAVAILABLE, result);

            const string ipversion      = parameters["ipversion"].String();
            const string endpoint       = parameters["endpoint"].String();
            const uint32_t noOfRequest  = parameters["packets"].Number();
            const string guid           = parameters["guid"].String();

            NMLOG_DEBUG("Trace from channel %u id %u, guid '%s'", context.ChannelId(), context.Sequence(),
                        guid.c_str());
            // Same flow as Ping.
            return _deferredReplies->Invoke(context,
                [&](DeferredReply::PendingReply&& reply) {
                    using Callback = Exchange::INetworkManager::ITraceCallback;
                    Callback* callback = Core::Service<Diagnostics::TraceReply>::Create<Callback>(
                        std::move(reply), endpoint, AddTraceSuccess);
                    const uint32_t rc = _networkManager->TraceAsync(ipversion, endpoint, noOfRequest, guid, callback);
                    callback->Release();
                    return rc;
                },
                TraceFailure, result);
        }

        uint32_t NetworkManager::SetHostname (const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string hostname{};

            if (parameters.HasLabel("hostname") && !parameters["hostname"].String().empty())
            {
                hostname = parameters["hostname"].String();
                if (_networkManager)
                    rc = _networkManager->SetHostname(hostname);
                else
                    rc = Core::ERROR_UNAVAILABLE;
            }
            else
            {
                NMLOG_ERROR("Invalid hostname length: %zu", hostname.length());
                rc = Core::ERROR_BAD_REQUEST;
            }

            returnJson(rc);
        }

        uint32_t NetworkManager::StartWiFiScan(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
	    	Exchange::INetworkManager::IStringIterator* frequencies = nullptr;
	    	Exchange::INetworkManager::IStringIterator* ssids = NULL;

            if (parameters.HasLabel("frequencies"))
			{
				JsonArray array = parameters["frequencies"].Array();
                std::vector<std::string> frequencyList;
	            JsonArray::Iterator index(array.Elements());

				while (index.Next() == true)
				{
                    if (Core::JSON::Variant::type::STRING == index.Current().Content())
					{
                        frequencyList.push_back(index.Current().String());
					}
					else
					{
						NMLOG_ERROR("Unexpected variant type in frequency array.");
	                    returnJson(rc);
					}
				}
                frequencies = Core::Service<RPC::StringIterator>::Create<RPC::IStringIterator>(frequencyList);
                if (frequencies == nullptr) {
                    returnJson(rc);
                }
			}

        	if (parameters.HasLabel("ssids"))
            {
                JsonArray array = parameters["ssids"].Array();
                std::vector<std::string> ssidslist;
	        	JsonArray::Iterator index(array.Elements());

				while (index.Next() == true)
                {
                    if (Core::JSON::Variant::type::STRING == index.Current().Content())
                    {
                        ssidslist.push_back(index.Current().String().c_str());
                    }
                    else
                    {
                        NMLOG_ERROR("Unexpected variant type in SSID array.");
						if (frequencies)
                			frequencies->Release();
                        returnJson(rc);
                    }
                }
                ssids = (Core::Service<RPC::StringIterator>::Create<RPC::IStringIterator>(ssidslist));
                if(ssids == nullptr){
					if (frequencies)
                		frequencies->Release();
                    returnJson(rc);
                }
            }

            if (_networkManager)
                rc = _networkManager->StartWiFiScan(frequencies, ssids);
            else
                rc = Core::ERROR_UNAVAILABLE;

			if (frequencies)
                frequencies->Release();

            if (ssids)
                ssids->Release();


            returnJson(rc);
        }

        uint32_t NetworkManager::StopWiFiScan(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            if (_networkManager)
                rc = _networkManager->StopWiFiScan();
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetKnownSSIDs(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            ::WPEFramework::RPC::IIteratorType<string, RPC::ID_STRINGITERATOR>* _ssids{};

            if (_networkManager)
                rc = _networkManager->GetKnownSSIDs(_ssids);

            if (Core::ERROR_NONE == rc)
            {
                if (_ssids != nullptr)
                {
                    JsonArray ssids;
                    string _resultItem_{};
                    while (_ssids->Next(_resultItem_) == true) { ssids.Add() = _resultItem_; }
                    _ssids->Release();

                    response["ssids"] = ssids;
                }
            }
            returnJson(rc);
        }

        static inline void logWifiParameters(const JsonObject& parameters)
        {
            string json;
            JsonObject ssidObj = JsonObject(parameters);
            if (ssidObj.HasLabel("passphrase"))
                ssidObj["passphrase"] = std::string("*******");
            if (ssidObj.HasLabel("private_key"))
                ssidObj["private_key"] =  std::string("*******");
            if (ssidObj.HasLabel("private_key_passwd"))
                ssidObj["private_key_passwd"] = std::string("*******");
            ssidObj.ToString(json);
            NMLOG_INFO("params=%s", json.c_str() );
        }

        uint32_t NetworkManager::AddToKnownSSIDs(const JsonObject& parameters, JsonObject& response)
        {
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::WiFiConnectTo ssid{};
            logWifiParameters(parameters);

            if (parameters.HasLabel("ssid") && parameters.HasLabel("passphrase"))
            {
                ssid.ssid            = parameters["ssid"].String();
                ssid.passphrase      = parameters["passphrase"].String();
                ssid.security        = static_cast <Exchange::INetworkManager::WIFISecurityMode> (parameters["security"].Number());

                if (_networkManager)
                    rc = _networkManager->AddToKnownSSIDs(ssid);
                else
                    rc = Core::ERROR_UNAVAILABLE;
            }

            returnJson(rc);
        }

        uint32_t NetworkManager::RemoveKnownSSID(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string ssid{};

            if (parameters.HasLabel("ssid"))
                ssid = parameters["ssid"].String();

            if (_networkManager)
                rc = _networkManager->RemoveKnownSSID(ssid);
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::ConnectToKnownSSID(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string ssid{};

            if (parameters.HasLabel("ssid"))
                ssid = parameters["ssid"].String();

            if (ssid.empty()) {
                NMLOG_WARNING("ssid not provided or empty in ConnectToKnownSSID request!");
                rc = Core::ERROR_BAD_REQUEST;
            }
            else if (_networkManager) {
                rc = _networkManager->ConnectToKnownSSID(ssid);
            }
            else {
                rc = Core::ERROR_UNAVAILABLE;
            }

            returnJson(rc);
        }

        uint32_t NetworkManager::WiFiConnect(const JsonObject& parameters, JsonObject& response)
        {
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::WiFiConnectTo ssid{};
            logWifiParameters(parameters);

            if (parameters.HasLabel("ssid"))
            {
                ssid.ssid = parameters["ssid"].String();

                if (parameters.HasLabel("passphrase"))
                    ssid.passphrase = parameters["passphrase"].String();

                if (parameters.HasLabel("bssid"))
                    ssid.bssid = parameters["bssid"].String();
                if (parameters.HasLabel("frequency"))
                {
                    int freq = parameters["frequency"].Number();
                    if (freq < 1 || freq > 3) {
                        NMLOG_WARNING("Invalid frequency value: %d (valid: 1=2.4GHz, 2=5GHz, 3=6GHz)", freq);
                        rc = Core::ERROR_BAD_REQUEST;
                        returnJson(rc);
                    }
                    ssid.frequency = static_cast <Exchange::INetworkManager::WIFIFrequency> (freq);
                }

                if (parameters.HasLabel("security"))
                    ssid.security= static_cast <Exchange::INetworkManager::WIFISecurityMode> (parameters["security"].Number());

                // Check Security modes
                if (parameters.HasLabel("eap"))
                    ssid.eap = parameters["eap"].String();
                if (parameters.HasLabel("eap_identity"))
                    ssid.eap_identity = parameters["eap_identity"].String();
                if (parameters.HasLabel("ca_cert"))
                    ssid.ca_cert = parameters["ca_cert"].String();
                if (parameters.HasLabel("client_cert"))
                    ssid.client_cert = parameters["client_cert"].String();
                if (parameters.HasLabel("private_key"))
                    ssid.private_key = parameters["private_key"].String();
                if (parameters.HasLabel("private_key_passwd"))
                    ssid.private_key_passwd = parameters["private_key_passwd"].String();
                if (parameters.HasLabel("persist"))
                    ssid.persist = parameters["persist"].Boolean();
                else
                    ssid.persist = true;
            }
            else
                NMLOG_WARNING("ssid not included in wifi connect request !");

            if (_networkManager)
                rc = _networkManager->WiFiConnect(ssid);
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::WiFiDisconnect(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            if (_networkManager)
                rc = _networkManager->WiFiDisconnect();
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetConnectedSSID(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::WiFiSSIDInfo ssidInfo{};

            if (_networkManager)
                rc = _networkManager->GetConnectedSSID(ssidInfo);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                response["ssid"] = ssidInfo.ssid;
                response["bssid"] = ssidInfo.bssid;
                response["security"] = JsonValue(ssidInfo.security);
                response["strength"] = ssidInfo.strength;
                response["frequency"] = ssidInfo.frequency;
                response["rate"] = ssidInfo.rate;
                response["noise"] = ssidInfo.noise;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::StartWPS(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string wps_pin{};
            Core::JSON::EnumType<Exchange::INetworkManager::WiFiWPS> method;

            if (parameters.HasLabel("method"))
            {
                if (parameters["method"].Content() == WPEFramework::Core::JSON::Variant::type::STRING)
                    method.FromString(parameters["method"].String());
                else if (parameters["method"].Content() == WPEFramework::Core::JSON::Variant::type::NUMBER)
                    method = static_cast <Exchange::INetworkManager::WiFiWPS> (parameters["method"].Number());

                if ((Exchange::INetworkManager::WIFI_WPS_PIN == method) && parameters.HasLabel("pin"))
                {
                    wps_pin = parameters["pin"].String();
                }
            }

            if (_networkManager)
                rc = _networkManager->StartWPS(method, wps_pin);
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::StopWPS(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;

            if (_networkManager)
                rc = _networkManager->StopWPS();
            else
                rc = Core::ERROR_UNAVAILABLE;

            returnJson(rc);
        }

        uint32_t NetworkManager::GetWifiState(const JsonObject& parameters, JsonObject& response)
        {
            Exchange::INetworkManager::WiFiState state;
            uint32_t rc = Core::ERROR_GENERAL;

            LOG_INPARAM();
            if (_networkManager)
                rc = _networkManager->GetWifiState(state);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                Core::JSON::EnumType<Exchange::INetworkManager::WiFiState> iState{state};
                response["state"] = JsonValue(state);
                response["status"] = iState.Data();
            }

            returnJson(rc);
        }

        uint32_t NetworkManager::GetWiFiSignalQuality(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            string ssid{};
            int strength = 0;
            int noise = 0;
            int snr = 0;
            Exchange::INetworkManager::WiFiSignalQuality quality{};

            if (_networkManager)
                rc = _networkManager->GetWiFiSignalQuality(ssid, strength, noise, snr, quality);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                Core::JSON::EnumType<Exchange::INetworkManager::WiFiSignalQuality> iquality(quality);
                response["ssid"]     = ssid;
                response["quality"]  = iquality.Data();
                response["snr"]      = snr;
                response["strength"] = strength;
                response["noise"]    = noise;
            }
            returnJson(rc);
        }

        uint32_t NetworkManager::GetSupportedSecurityModes(const JsonObject& parameters, JsonObject& response)
        {
            LOG_INPARAM();
            uint32_t rc = Core::ERROR_GENERAL;
            Exchange::INetworkManager::ISecurityModeIterator* securityModes{};

            if (_networkManager)
                rc = _networkManager->GetSupportedSecurityModes(securityModes);
            else
                rc = Core::ERROR_UNAVAILABLE;

            if (Core::ERROR_NONE == rc)
            {
                if (securityModes != nullptr)
                {
                    JsonObject modes{};
                    Exchange::INetworkManager::WIFISecurityModeInfo _resultItem_{};
                    while (securityModes->Next(_resultItem_) == true)
                    {
                        modes.Set(_resultItem_.securityName.c_str(), JsonValue(_resultItem_.security));
                    }
                    response["security"] = modes;
                    securityModes->Release();
                }
            }
            returnJson(rc);
        }

        void NetworkManager::onInterfaceStateChange(const Exchange::INetworkManager::InterfaceState state, const string& interface)
        {
            Core::JSON::EnumType<Exchange::INetworkManager::InterfaceState> iState{state};
            JsonObject parameters;
            parameters["state"] = JsonValue(state);
            parameters["status"] = iState.Data();
            parameters["interface"] = interface;

            LOG_INPARAM();
            Notify(_T("onInterfaceStateChange"), parameters);
        }

        void NetworkManager::onActiveInterfaceChange(const string& prevActiveInterface, const string& currentActiveinterface)
        {
            JsonObject parameters;
            parameters["prevActiveInterface"] = prevActiveInterface;
            parameters["currentActiveInterface"] = currentActiveinterface;

            LOG_INPARAM();
            Notify(_T("onActiveInterfaceChange"), parameters);
        }

        void NetworkManager::onIPAddressChange(const string& interface, const string& ipversion, const string& ipaddress, const Exchange::INetworkManager::IPStatus status)
        {
            Core::JSON::EnumType<Exchange::INetworkManager::IPStatus> iStatus{status};
            JsonObject parameters;
            parameters["interface"] = interface;
            parameters["ipversion"] = ipversion;
            parameters["ipaddress"] = ipaddress;
            parameters["status"] = iStatus.Data();

            LOG_INPARAM();
            Notify(_T("onIPAddressChange"), parameters);
        }

        void NetworkManager::onRouteChange(const string& interface, const string& ipversion, const string& ipaddress, const string& gateway, const string& primarydns)
        {
            JsonObject parameters;
            parameters["interface"]  = interface;
            parameters["ipversion"]  = ipversion;
            parameters["ipaddress"]  = ipaddress;
            parameters["gateway"]    = gateway;
            parameters["primarydns"] = primarydns;

            LOG_INPARAM();
            Notify(_T("onRouteChange"), parameters);
        }

        void NetworkManager::onInternetStatusChange(const Exchange::INetworkManager::InternetStatus prevState, const Exchange::INetworkManager::InternetStatus currState, const string& interface, const string& reason)
        {
            JsonObject parameters;
            Core::JSON::EnumType<Exchange::INetworkManager::InternetStatus> prevStatus(prevState);
            Core::JSON::EnumType<Exchange::INetworkManager::InternetStatus> currStatus(currState);
            parameters["prevState"] = JsonValue(prevState);
            parameters["prevStatus"] = prevStatus.Data();
            parameters["state"] = JsonValue(currState);
            parameters["status"] = currStatus.Data();
            parameters["interface"] = interface;
            if (currState == Exchange::INetworkManager::INTERNET_NOT_AVAILABLE && !reason.empty()) {
                parameters["reason"] = reason;
            }

            LOG_INPARAM();
            Notify(_T("onInternetStatusChange"), parameters);
            /* if new state is fully connectd set the internet subsystem only once */
            static bool isInternetSet = false;
            if(!isInternetSet && currState == Exchange::INetworkManager::InternetStatus::INTERNET_FULLY_CONNECTED)
            {
                PublishToThunderAboutInternet();
                isInternetSet = true;
            }
        }

        void NetworkManager::onAvailableSSIDs(const string& jsonOfScanResults)
        {
            JsonObject parameters;
            JsonArray scanResults;
            scanResults.FromString(jsonOfScanResults);
            parameters["ssids"] = scanResults;

            NMLOG_INFO("Event with %d SSIDs as, %s", scanResults.Length(), jsonOfScanResults.c_str());
            Notify(_T("onAvailableSSIDs"), parameters);
        }

        void NetworkManager::onWiFiStateChange(const Exchange::INetworkManager::WiFiState state, const string& ssid)
        {
            JsonObject parameters;
            Core::JSON::EnumType<Exchange::INetworkManager::WiFiState> iState{state};
            parameters["state"] = JsonValue(state);
            parameters["status"] = iState.Data();
            parameters["ssid"] = ssid;

            LOG_INPARAM();
            Notify(_T("onWiFiStateChange"), parameters);
        }

        void NetworkManager::onWiFiSignalQualityChange(const string& ssid, const int strength, const int noise, const int snr, const Exchange::INetworkManager::WiFiSignalQuality quality)
        {
            Core::JSON::EnumType<Exchange::INetworkManager::WiFiSignalQuality> iquality(quality);
            JsonObject parameters;
            parameters["ssid"]     = ssid;
            parameters["quality"]  = iquality.Data();
            parameters["snr"]      = snr;
            parameters["strength"] = strength;
            parameters["noise"]    = noise;

            LOG_INPARAM();
            Notify(_T("onWiFiSignalQualityChange"), parameters);
        }
    }
}
