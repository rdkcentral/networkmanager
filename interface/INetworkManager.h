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

// @stubgen:include <com/IIteratorType.h>

namespace WPEFramework
{
    namespace Exchange
    {
        enum myIDs {
            ID_NETWORKMANAGER                               = 0x800004E0,
            ID_NETWORKMANAGER_NOTIFICATION                  = ID_NETWORKMANAGER + 1,
            ID_NETWORKMANAGER_INTERFACE_DETAILS_ITERATOR    = ID_NETWORKMANAGER + 2,
            ID_NETWORKMANAGER_WIFI_SECURITY_MODE_ITERATOR   = ID_NETWORKMANAGER + 3,
            ID_NETWORKMANAGER_PING_CALLBACK                 = ID_NETWORKMANAGER + 4,
            ID_NETWORKMANAGER_TRACE_CALLBACK                = ID_NETWORKMANAGER + 5
        };

        /* @json @text:keep */
        struct EXTERNAL INetworkManager: virtual public Core::IUnknown
        {
            // All interfaces require a unique ID, defined in Ids.h
            enum { ID = ID_NETWORKMANAGER };

            // Define the RPC methods
            enum InterfaceType : uint8_t {
                INTERFACE_TYPE_UNKNOWN  /* @text: UNKNOWN */,
                INTERFACE_TYPE_ETHERNET /* @text: ETHERNET */,
                INTERFACE_TYPE_WIFI     /* @text: WIFI */,
                INTERFACE_TYPE_P2P      /* @text: P2P */,
            };

            struct EXTERNAL InterfaceDetails {
                InterfaceType type;
                string        name;
                string        mac;
                bool          enabled;
                bool          connected;
            };

            enum IPVersion : uint8_t
            {
                IP_ADDRESS_V4       /* @text: IPv4 */,
                IP_ADDRESS_V6       /* @text: IPv6 */,
            };

            enum IPStatus : uint8_t
            {
                IP_LOST     /* @text: LOST */,
                IP_ACQUIRED /* @text: ACQUIRED */,
            };

            struct EXTERNAL IPAddress {
                string ipversion    /* @text: ipversion */;
                bool autoconfig     /* @text: autoconfig */;
                string dhcpserver   /* @text: dhcpserver */;
                string ula          /* @text: ula */;
                string ipaddress    /* @text: ipaddress */;
                uint32_t prefix     /* @text: prefix */;
                string gateway      /* @text: gateway */;
                string primarydns   /* @text: primarydns */;
                string secondarydns /* @text: secondarydns */;
            };

            // Define the RPC methods
            enum InternetStatus : uint8_t
            {
                INTERNET_NOT_AVAILABLE      /* @text: NO_INTERNET */,
                INTERNET_LIMITED            /* @text: LIMITED_INTERNET */,
                INTERNET_CAPTIVE_PORTAL     /* @text: CAPTIVE_PORTAL */,
                INTERNET_FULLY_CONNECTED    /* @text: FULLY_CONNECTED */,
                INTERNET_UNKNOWN            /* @text: UNKNOWN */,
            };

            enum WiFiWPS : uint8_t
            {
                WIFI_WPS_PBC                /* @text: PBC */,
                WIFI_WPS_PIN                /* @text: PIN */,
                WIFI_WPS_SERIALIZED_PIN     /* @text: SERIALIZED_PIN */,
            };

            enum WIFISecurityMode : uint8_t
            {
                WIFI_SECURITY_NONE          /* @text: NONE */,
                WIFI_SECURITY_WPA_PSK       /* @text: WPA-PSK */,
                WIFI_SECURITY_SAE           /* @text: SAE */,
                WIFI_SECURITY_EAP           /* @text: EAP */,
            };

            enum WIFIFrequency : uint8_t
            {
                WIFI_FREQUENCY_ALL           /* @text: ALL */,
                WIFI_FREQUENCY_2_4_GHZ       /* @text: 2.4GHz */,
                WIFI_FREQUENCY_5_GHZ         /* @text: 5GHz */,
                WIFI_FREQUENCY_6_GHZ         /* @text: 6GHz */,
            };

            struct EXTERNAL WiFiScanResults {
                    string           ssid;
                    WIFISecurityMode security;
                    string           strength;
                    string           frequency;
            };

            struct EXTERNAL WiFiConnectTo {
                    string           ssid;
                    string           passphrase;
                    string           bssid;
                    WIFIFrequency    frequency;
                    WIFISecurityMode security;
                    string           ca_cert;
                    string           client_cert;
                    string           private_key;
                    string           private_key_passwd;
                    string           eap;
                    string           eap_identity;
                    string           eap_password;
                    string           eap_phase1;
                    string           eap_phase2;
                    bool             persist;
            };

            struct EXTERNAL WiFiSSIDInfo {
                    string             ssid;
                    string             bssid;
                    WIFISecurityMode   security;
                    int32_t            strength;
                    double             frequency;
                    int32_t            rate;
                    int32_t            noise;
            };

            struct EXTERNAL WIFISecurityModeInfo {
                WIFISecurityMode security;
                string           securityName;
            };

            enum WiFiSignalQuality : uint8_t
            {
                WIFI_SIGNAL_DISCONNECTED    /* @text: Disconnected */,
                WIFI_SIGNAL_WEAK            /* @text: Weak */,
                WIFI_SIGNAL_FAIR            /* @text: Fair */,
                WIFI_SIGNAL_GOOD            /* @text: Good */,
                WIFI_SIGNAL_EXCELLENT       /* @text: Excellent */
            };

            enum Logging : uint8_t
            {
                LOG_LEVEL_FATAL,
                LOG_LEVEL_ERROR,
                LOG_LEVEL_WARNING,
                LOG_LEVEL_INFO,
                LOG_LEVEL_DEBUG
            };

           // The state of the interface 
            enum InterfaceState : uint8_t
            {
                INTERFACE_ADDED,
                INTERFACE_LINK_UP,
                INTERFACE_LINK_DOWN,
                INTERFACE_ACQUIRING_IP,
                INTERFACE_REMOVED,
                INTERFACE_DISABLED
            };

            enum WiFiState : uint8_t
            {
                WIFI_STATE_UNINSTALLED,
                WIFI_STATE_DISABLED,
                WIFI_STATE_DISCONNECTED,
                WIFI_STATE_PAIRING,
                WIFI_STATE_CONNECTING,
                WIFI_STATE_CONNECTED,
                WIFI_STATE_SSID_NOT_FOUND,
                WIFI_STATE_SSID_CHANGED,
                WIFI_STATE_CONNECTION_LOST,
                WIFI_STATE_CONNECTION_FAILED,
                WIFI_STATE_CONNECTION_INTERRUPTED,
                WIFI_STATE_INVALID_CREDENTIALS,
                WIFI_STATE_AUTHENTICATION_FAILED,
                WIFI_STATE_ERROR,
                WIFI_STATE_INVALID
            };

            using IInterfaceDetailsIterator = RPC::IIteratorType<InterfaceDetails,     ID_NETWORKMANAGER_INTERFACE_DETAILS_ITERATOR>;
            using ISecurityModeIterator     = RPC::IIteratorType<WIFISecurityModeInfo, ID_NETWORKMANAGER_WIFI_SECURITY_MODE_ITERATOR>;
            using IStringIterator           = RPC::IIteratorType<string,               RPC::ID_STRINGITERATOR>;

            /* @brief Get all the Available Interfaces */
            virtual uint32_t GetAvailableInterfaces (IInterfaceDetailsIterator*& interfaces/* @out */) = 0;

            /* @brief Get the Primary Interface used for external world communication */
            virtual uint32_t GetPrimaryInterface (string& interface /* @out */, InterfaceType& type /* @out */) = 0;

            /* @brief Enable/Disable the given interface */
            virtual uint32_t SetInterfaceState (const string& interface /* @in */, const bool enabled /* @in */) = 0;
            /* @brief Get the state of given interface */
            virtual uint32_t GetInterfaceState (const string& interface /* @in */, bool& enabled /* @out */) = 0;

            /* @brief Get IP Address Of the Interface */
            virtual uint32_t GetIPSettings(string& interface /* @inout */, const string& ipversion /* @in */, IPAddress& address /* @out */) = 0;
            /* @brief Set IP Address Of the Interface */
            virtual uint32_t SetIPSettings(const string& interface /* @in */, const IPAddress& address /* @in */) = 0;

            /* @brief Get STUN Endpoint to be used for identifying Public IP */
            virtual uint32_t GetStunEndpoint (string &endpoint /* @out */, uint32_t &port /* @out */, uint32_t &timeout /* @out */, uint32_t &cacheLifetime/* @out */) const = 0;
            /* @brief Set STUN Endpoint to be used to identify Public IP */
            virtual uint32_t SetStunEndpoint (const string& endpoint /* @in */, const uint32_t port /* @in */, const uint32_t timeout /* @in */, const uint32_t cacheLifetime /* @in */)  = 0;

            /* @brief Get ConnectivityTest Endpoints */
            virtual uint32_t GetConnectivityTestEndpoints(IStringIterator*& endpoints/* @out */) const = 0;
            /* @brief Set ConnectivityTest Endpoints */
            virtual uint32_t SetConnectivityTestEndpoints(IStringIterator* const endpoints /* @in */) = 0;

            /* @brief Get Internet Connectivity Status */ 
            virtual uint32_t IsConnectedToInternet(string &ipversion /* @inout */, string &interface /* @inout */, InternetStatus& status /* @out */, string& reason /* @out */ = EmptyReason()) = 0;

            /* @brief Get Authentication URL if the device is behind Captive Portal */ 
            virtual uint32_t GetCaptivePortalURI(string &uri/* @out */) const = 0;

            /* @brief Get the Public IP used for external world communication */
            virtual uint32_t GetPublicIP (string& interface /* @inout */, string &ipversion /* @inout */,  string& ipaddress /* @out */) = 0;

            /* @brief Run ping and return the result. Deprecated: blocks the implementation for the duration of the ping; use PingAsync. */
            virtual uint32_t Ping (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t count /* @in */, const uint16_t timeout /* @in */, const string guid /* @in */, string& response /* @out */) = 0;

            /* @brief Run traceroute and return the result. Deprecated: blocks the implementation for the duration of the trace; use TraceAsync. */
            virtual uint32_t Trace (const string ipversion /* @in */,  const string endpoint /* @in */, const uint32_t nqueries /* @in */, const string guid /* @in */, string& response /* @out */) = 0;

            /* @brief Set the dhcp hostname */
            virtual uint32_t SetHostname(const string& hostname /* @in */) = 0;

            // WiFi Specific Methods
            /* @brief Initiate a WIFI Scan; This is Async method and returns the scan results as Event */
            virtual uint32_t StartWiFiScan(IStringIterator* const frequencies /* @in */, IStringIterator* const ssids/* @in */) = 0;
            virtual uint32_t StopWiFiScan(void) = 0;

            virtual uint32_t GetKnownSSIDs(IStringIterator*& ssids /* @out */) = 0;
            virtual uint32_t AddToKnownSSIDs(const WiFiConnectTo& ssid /* @in */) = 0;
            virtual uint32_t RemoveKnownSSID(const string& ssid /* @in */) = 0;
            virtual uint32_t ConnectToKnownSSID(const string& ssid /* @in */) = 0;

            virtual uint32_t WiFiConnect(const WiFiConnectTo& ssid /* @in */) = 0;
            virtual uint32_t WiFiDisconnect(void) = 0;
            virtual uint32_t GetConnectedSSID(WiFiSSIDInfo&  ssidInfo /* @out */) = 0;

            virtual uint32_t StartWPS(const WiFiWPS& method /* @in */, const string& pin /* @in */) = 0;
            virtual uint32_t StopWPS(void) = 0;
            virtual uint32_t GetWifiState(WiFiState &state /* @out */) = 0;
            virtual uint32_t GetWiFiSignalQuality(string& ssid /* @out */, int& strength /* @out */, int& noise /* @out */, int& snr /* @out */, WiFiSignalQuality& quality /* @out */) = 0;
            virtual uint32_t GetSupportedSecurityModes(ISecurityModeIterator*& modes/* @out */) const = 0;

            /* @brief Set the network manager plugin log level */
            virtual uint32_t SetLogLevel(const Logging& level /* @in */) = 0;
            virtual uint32_t GetLogLevel(Logging& level /* @out */) = 0;

            /* @brief Configure the Network Manager plugin */
            virtual uint32_t Configure(const string configLine/* @in */) = 0;

            /* @event */
            struct EXTERNAL INotification : virtual public Core::IUnknown
            {
                enum { ID = ID_NETWORKMANAGER_NOTIFICATION };

                // Network Notifications that other processes can subscribe to
                virtual void onInterfaceStateChange(const InterfaceState state /* @in */, const string& interface /* @in */){};
                virtual void onActiveInterfaceChange(const string& prevActiveInterface /* @in */, const string& currentActiveInterface /* @in */){};
                virtual void onIPAddressChange(const string& interface /* @in */, const string& ipversion /* @in */, const string& ipaddress /* @in */, const IPStatus status /* @in */){};
                virtual void onInternetStatusChange(const InternetStatus prevState /* @in */, const InternetStatus currState /* @in */, const string& interface /* @in */, const string& reason /* @in */){};

                // WiFi Notifications that other processes can subscribe to
                virtual void onAvailableSSIDs(const string& jsonOfScanResults /* @in */){};
                virtual void onWiFiStateChange(const WiFiState state /* @in */, const string& ssid /* @in */){};
                virtual void onWiFiSignalQualityChange(const string& ssid /* @in */, const int strength /* @in */, const int noise /* @in */, const int snr /* @in */, const WiFiSignalQuality quality /* @in */){};
                virtual void onRouteChange(const string& interface /* @in */, const string& ipversion /* @in */, const string& ipaddress /* @in */, const string& gateway /* @in */, const string& primarydns /* @in */){};
            };

            // Allow other processes to register/unregister from our notifications
            virtual uint32_t Register(INetworkManager::INotification* notification) = 0;
            virtual uint32_t Unregister(INetworkManager::INotification* notification) = 0;

            // Parsed summary of one ping run. Text fields keep ping's own formatting.
            struct EXTERNAL PingResult {
                bool success;                   // ping ran and exited successfully
                string error;                   // empty when there is no error
                bool countsReported;            // ping printed "N packets transmitted, M received, L% packet loss"
                int32_t packetsTransmitted;     // valid when countsReported
                int32_t packetsReceived;        // valid when countsReported
                string packetLoss;              // valid when countsReported; as printed, without '%'
                string tripMin;                 // round-trip times as printed; empty when not reported
                string tripAvg;
                string tripMax;
                string tripStdDev;
            };

            // Contract for IPingCallback and ITraceCallback: Completed() is called on one thread shared by
            // every PingAsync/TraceAsync result, so it must return promptly and must not wait for the result
            // of another PingAsync or TraceAsync request. That includes calling the org.rdk.NetworkManager or
            // org.rdk.Network Ping/Trace JSON-RPC methods, which use them. Such a wait cannot end before
            // Completed() returns: it deadlocks, or lasts until the COM-RPC call times out. The synchronous
            // Ping/Trace may be called. An in-process callback must also not release the last reference to
            // this INetworkManager from Completed() or Release(): the implementation would be destroyed on the
            // thread that is delivering the result.
            // A COM-RPC caller's Completed() must not return before that caller's own PingAsync/TraceAsync call
            // has returned (it can arrive first). The implementation calls Release() right after Completed(),
            // while Thunder R4 adds the implementation's reference on the caller's side only when PingAsync
            // returns; a Release() that overtakes it destroys the callback too early and crashes the caller.

            // Receives the result of one PingAsync request.
            struct EXTERNAL IPingCallback : virtual public Core::IUnknown
            {
                enum { ID = ID_NETWORKMANAGER_PING_CALLBACK };

                virtual void Completed(const uint32_t result /* @in */, const PingResult& ping /* @in */) = 0;
            };

            // Receives the result of one TraceAsync request; output is traceroute's merged stdout and stderr.
            struct EXTERNAL ITraceCallback : virtual public Core::IUnknown
            {
                enum { ID = ID_NETWORKMANAGER_TRACE_CALLBACK };

                virtual void Completed(const uint32_t result /* @in */, const string& output /* @in */) = 0;
            };

            // PingAsync/TraceAsync return as soon as the request is queued:
            //  - an error code (ERROR_BAD_REQUEST, ERROR_INPROGRESS when that kind's queue is full, ERROR_UNAVAILABLE)
            //    means nothing was queued and the callback will never be called;
            //  - ERROR_NONE means the implementation holds a reference to the callback until the request ends with
            //    exactly one of: Completed(), then Release(); or Release() without Completed(), when the
            //    implementation stops or its process dies. A caller that waits should treat its callback being
            //    destroyed without Completed() as ERROR_UNAVAILABLE, and still use a timeout of its own.
            // Use one callback object per request: Completed() does not say which request it belongs to. guid only
            // names the request in the implementation's log.

            /* @json:omit */
            /* @brief Start ping and return immediately; callback->Completed() is called once with the result unless the implementation shuts down first. */
            virtual uint32_t PingAsync(const string ipversion /* @in */, const string endpoint /* @in */,
                                       const uint32_t count /* @in */, const uint16_t timeout /* @in */,
                                       const string guid /* @in */, IPingCallback* callback /* @in */) = 0;

            /* @json:omit */
            /* @brief Start traceroute and return immediately; callback->Completed() is called once with the result unless the implementation shuts down first. */
            virtual uint32_t TraceAsync(const string ipversion /* @in */, const string endpoint /* @in */,
                                        const uint32_t nqueries /* @in */, const string guid /* @in */,
                                        ITraceCallback* callback /* @in */) = 0;
	private:
            static string& EmptyReason()
            {
                static thread_local string reason;
                return reason;
            }
        };
    }
}
