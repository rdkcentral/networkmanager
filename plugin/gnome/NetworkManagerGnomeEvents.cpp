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

#include <stdlib.h>
#include <stdio.h>
#include <glib.h>
#include <thread>
#include <string>
#include <map>
#include <mutex>
#include <utility>
#include <NetworkManager.h>
#include "Module.h"
#include "NetworkManagerGnomeEvents.h"
#include "NetworkManagerLogger.h"
#include "NetworkManagerSecretAgent.h"
#include "NetworkManagerGnomeUtils.h"
#include "NetworkManagerGnomeWIFI.h"
#include "NetworkManagerGnomePropertyFollower.h"
#include "NetworkManagerImplementation.h"
#include "INetworkManager.h"
#include <set>

#ifdef ENABLE_MIGRATION_MFRMGR_SUPPORT
#include "NetworkManagerGnomeMfrMgr.h"
#endif

namespace WPEFramework
{
    namespace Plugin
    {

    extern NetworkManagerImplementation* _instance;
    static GnomeNetworkManagerEvents *_nmEventInstance = nullptr;

    /* Gnome-owned interface-state cache (raw NMDeviceState + MAC per interface).
       Written only by the event monitor; read by the proxy's pure readers. */
    static std::map<std::string, GnomeNetworkManagerEvents::InterfaceStateInfo> _ifaceStateCache;
    static std::mutex _ifaceStateCacheMutex;

    /* WiFi connection snapshot served to GetConnectedSSID / GetWifiState.
       Default-constructed (present == false) answers as "no WiFi device". */
    static GnomeNetworkManagerEvents::WifiConnSnapshot _wifiConnCache;
    static std::mutex _wifiConnCacheMutex;

    std::mutex hostnameMutex;

    bool setHostname(NMConnection *connection, const std::string& hostname)
    {
        GError *error = NULL;
        NMSettingIPConfig *sIPv4 = NULL;
        NMSettingIPConfig *sIPv6 = NULL;
        bool needChange = false;

        if(connection == NULL) {
            NMLOG_ERROR("Connection is NULL");
            return false;
        }

        sIPv4 = nm_connection_get_setting_ip4_config(connection);
        if (sIPv4) {
            const char* existingHostname = nm_setting_ip_config_get_dhcp_hostname(sIPv4);
            gboolean sendHostname = nm_setting_ip_config_get_dhcp_send_hostname(sIPv4);

            if (!sendHostname || !existingHostname || hostname != existingHostname) {
                needChange = true;
            }
        }
        else
            needChange = true;

        sIPv6 = nm_connection_get_setting_ip6_config(connection);
        if (sIPv6) {
            const char* existingHostname = nm_setting_ip_config_get_dhcp_hostname(sIPv6);
            gboolean sendHostname = nm_setting_ip_config_get_dhcp_send_hostname(sIPv6);

            if (!sendHostname || !existingHostname || hostname != existingHostname) {
                needChange = true;
            }
        }
        else
            needChange = true;

        if (!needChange) {
            NMLOG_DEBUG("Hostname already set to '%s', no changes needed", hostname.c_str());
            return true;
        }

        NMLOG_DEBUG("Setting hostname to '%s' for connection '%s'", hostname.c_str(), nm_connection_get_id(connection));

        if (!sIPv4) {
            sIPv4 = NM_SETTING_IP_CONFIG(nm_setting_ip4_config_new());
            nm_connection_add_setting(connection, NM_SETTING(sIPv4));
        }
        g_object_set(sIPv4,
                    NM_SETTING_IP_CONFIG_DHCP_HOSTNAME, hostname.c_str(),
                    NM_SETTING_IP_CONFIG_DHCP_SEND_HOSTNAME, TRUE,
                    NULL);

        if (!sIPv6) {
            sIPv6 = NM_SETTING_IP_CONFIG(nm_setting_ip6_config_new());
            nm_connection_add_setting(connection, NM_SETTING(sIPv6));
        }
        g_object_set(sIPv6,
                    NM_SETTING_IP_CONFIG_DHCP_HOSTNAME, hostname.c_str(),
                    NM_SETTING_IP_CONFIG_DHCP_SEND_HOSTNAME, TRUE,
                    NULL);

        // TODO: Use nm_remote_connection_commit_changes_async to avoid stalling event delivery.
        const gboolean committed = nm_remote_connection_commit_changes(
            NM_REMOTE_CONNECTION(connection), TRUE, NULL, &error);
        if (!committed || error != nullptr) {
            NMLOG_ERROR("Failed to commit changes: %s", error ? error->message : "commit returned failure");
            if (error)
                g_error_free(error);
            return false;
        }

        NMLOG_INFO("DHCP hostname set to '%s' for connection '%s'", hostname.c_str(), nm_connection_get_id(connection));
        return true;
    }

    static std::string resolveHostname()
    {
        std::string hostname;
        if (!nmUtils::readPersistentHostname(hostname))
            hostname = nmUtils::deviceHostname();
        if (hostname.empty())
            NMLOG_WARNING("Hostname is empty. No modification will be made to NM connections.");
        return hostname;
    }

    static void checkAndSetHostname(NMRemoteConnection *connection, const std::string& hostname)
    {
        if (connection == nullptr || hostname.empty())
            return;

        const char *iface = nm_connection_get_interface_name(NM_CONNECTION(connection));
        if (iface == nullptr) {
            NMLOG_WARNING("Interface name is null");
            return;
        }

        // Hostname update is required only for auto-generated Ethernet connections.
        // Other WIFI connections handle hostname during connection setup.
        if (iface != std::string(nmUtils::ethIface()))
        {
            NMLOG_DEBUG("Interface '%s' is not the Ethernet interface. Skipping hostname set.", iface);
            return;
        }

        setHostname(NM_CONNECTION(connection), hostname);
    }

    static void connectionAddedCb(NMClient *client, NMRemoteConnection *connection, gpointer userData)
    {
        std::lock_guard<std::mutex> hostnameLock(hostnameMutex);
        NMLOG_INFO("hostname lock acquired: connection added");
        checkAndSetHostname(connection, resolveHostname());
    }

    static void connectionRemovedCb(NMClient *client, NMRemoteConnection *connection, gpointer userData)
    {
        NMConnection *nmConnection = NM_CONNECTION(connection);
        NMLOG_INFO(" connection removed: '%s'", nm_connection_get_id(nmConnection) ? nm_connection_get_id(nmConnection) : "unknown");
        // Additional logic for connection removal can be added here if needed
    }

    bool GnomeNetworkManagerEvents::isInterfaceStateEnabled(NMDeviceState state)
    {
        return (state >= NM_DEVICE_STATE_UNAVAILABLE);
    }

    bool GnomeNetworkManagerEvents::isInterfaceStateConnected(NMDeviceState state)
    {
        return (state > NM_DEVICE_STATE_DISCONNECTED && state < NM_DEVICE_STATE_DEACTIVATING);
    }

    void GnomeNetworkManagerEvents::updateInterfaceStateCache(const std::string& iface, NMDeviceState state, const char* mac)
    {
        if (iface.empty())
            return;
        std::lock_guard<std::mutex> lock(_ifaceStateCacheMutex);
        InterfaceStateInfo& info = _ifaceStateCache[iface];
        info.state   = state;
        info.present = true;
        if (mac != nullptr && mac[0] != '\0')
            info.mac = mac; // keep in sync when NM reports a new/randomized HW address
    }

    void GnomeNetworkManagerEvents::removeInterfaceStateCache(const std::string& iface)
    {
        std::lock_guard<std::mutex> lock(_ifaceStateCacheMutex);
        _ifaceStateCache.erase(iface);
    }

    bool GnomeNetworkManagerEvents::getInterfaceStateCache(const std::string& iface, InterfaceStateInfo& out)
    {
        std::lock_guard<std::mutex> lock(_ifaceStateCacheMutex);
        auto it = _ifaceStateCache.find(iface);
        if (it == _ifaceStateCache.end() || !it->second.present)
            return false;
        out = it->second;
        return true;
    }

    void GnomeNetworkManagerEvents::setWifiConnCache(const WifiConnSnapshot& snapshot)
    {
        std::lock_guard<std::mutex> lock(_wifiConnCacheMutex);
        _wifiConnCache = snapshot;
    }

    GnomeNetworkManagerEvents::WifiConnSnapshot GnomeNetworkManagerEvents::getWifiConnCache()
    {
        std::lock_guard<std::mutex> lock(_wifiConnCacheMutex);
        return _wifiConnCache;
    }

    void GnomeNetworkManagerEvents::refreshWifiConnCache(NMDevice* wifiDevice)
    {
        WifiConnSnapshot snapshot;
        if (wifiDevice != nullptr && NM_IS_DEVICE_WIFI(wifiDevice))
        {
            snapshot.present = true;
            snapshot.state = nm_device_get_state(wifiDevice);
            NMAccessPoint* activeAP = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(wifiDevice));
            if (activeAP != nullptr)
            {
                snapshot.hasActiveAP = true;
                getApInfo(activeAP, snapshot.ssidInfo, false);
            }
        }
        setWifiConnCache(snapshot);
        NMLOG_DEBUG("wifi connection cache: present=%d state=%d activeAP=%d ssid=%s",
                    snapshot.present, static_cast<int>(snapshot.state), snapshot.hasActiveAP, snapshot.ssidInfo.ssid.c_str());
    }

    /* Plain cast: the follower only needs the pointer; tests may stub the getter. */
    static GObject* activeAccessPointOf(GObject* wifiDevice)
    {
        return reinterpret_cast<GObject*>(nm_device_wifi_get_active_access_point(reinterpret_cast<NMDeviceWifi*>(wifiDevice)));
    }

    static void wifiConnChanged(GObject* wifiDevice, gpointer)
    {
        GnomeNetworkManagerEvents::refreshWifiConnCache(reinterpret_cast<NMDevice*>(wifiDevice));
    }

    /* Every active-AP property the snapshot holds; see refreshWifiConnCache / getApInfo. */
    static PropertyFollower _wifiApFollower(NM_DEVICE_WIFI_ACTIVE_ACCESS_POINT, &activeAccessPointOf,
        { NM_ACCESS_POINT_SSID, NM_ACCESS_POINT_BSSID, NM_ACCESS_POINT_STRENGTH, NM_ACCESS_POINT_FREQUENCY,
          NM_ACCESS_POINT_FLAGS, NM_ACCESS_POINT_WPA_FLAGS, NM_ACCESS_POINT_RSN_FLAGS, NM_ACCESS_POINT_MAX_BITRATE },
        &wifiConnChanged, nullptr);

    void GnomeNetworkManagerEvents::startWifiConnTracking(NMDevice* wifiDevice)
    {
        if (wifiDevice != nullptr && NM_IS_DEVICE_WIFI(wifiDevice))
            _wifiApFollower.start(G_OBJECT(wifiDevice));
        else
            _wifiApFollower.stop();
        refreshWifiConnCache(wifiDevice);
    }

    void GnomeNetworkManagerEvents::stopWifiConnTracking()
    {
        _wifiApFollower.stop();
        setWifiConnCache(WifiConnSnapshot{});
    }

    static void primaryConnectionCb(NMClient *client, GParamSpec *param, NMEvents *nmEvents)
    {
        NMActiveConnection *primaryConn;
        const char *activeConnId = NULL;
        const char *connectionTyp = NULL;
        primaryConn = nm_client_get_primary_connection(client);
        nmEvents->activeConn = primaryConn;
        std::string newIface ="unknown";
        if (primaryConn)
        {
            activeConnId = nm_active_connection_get_id(primaryConn);
            connectionTyp = nm_active_connection_get_connection_type(primaryConn);
            NMLOG_INFO("active connection - %s (%s)", activeConnId, connectionTyp);

            if (connectionTyp != nullptr && 0 == strncmp("802-3-ethernet", connectionTyp, sizeof("802-3-ethernet")) && string("eth0_missing") != nmUtils::ethIface())
                newIface = nmUtils::ethIface();
            else if(connectionTyp != nullptr && 0 == strncmp("802-11-wireless", connectionTyp, sizeof("802-11-wireless")) && string("wlan0_missing") != nmUtils::wlanIface())
                newIface = nmUtils::wlanIface();
            else {
                NMLOG_WARNING("Active connection not valid: Ethernet/WiFi ID: %s", connectionTyp ? connectionTyp : "unknown");
                return; // if not good don't report the evnet
            }

            if (_instance != nullptr) {
                if (_instance->getDefaultInterface() != newIface) {
                    _instance->setDefaultInterface(newIface);
                    NMLOG_INFO("default interface is %s", newIface.c_str());
                }
            }

            GnomeNetworkManagerEvents::onActiveInterfaceChangeCb(std::move(newIface));
        }
        else
        {
            GnomeNetworkManagerEvents::onActiveInterfaceChangeCb(std::move(newIface));
            NMLOG_WARNING("now there's no active connection");
        }
    }

    /* Refresh the per-interface/per-family IP cache from current libnm state and
       emit acquired/lost events for address-set differences.

       Build a fresh IpFamilyCache from current libnm state for one device/family,
       swap it into _instance under the cache mutex, then emit acquired/lost events
       for any address-set differences outside the lock. */
    static void refreshIpFamilyCache(NMDevice* device, bool isIPv6)
    {
        if (!device || !NM_IS_DEVICE(device) || !_instance)
            return;

        const char* iface = nm_device_get_iface(device);
        if (!iface) return;
        std::string ifname = iface;

        bool isEth  = (ifname == nmUtils::ethIface());
        bool isWlan = (ifname == nmUtils::wlanIface());
        if (!isEth && !isWlan) return;

        /* Build the new snapshot locally (no locks held during NM calls).
         * Skip the NM read when the device is in a disconnected/down state
         * so that newCache stays empty and the diff emits IP_LOST for every
         * address still in the cache.  This also prevents spurious
         * "IP acquired" events from intermediate NM signals (nameserver,
         * gateway clearing) that fire after the cache has been emptied
         * but before NM clears addresses on the config object. */
        NMDeviceState devState = nm_device_get_state(device);
        bool skipRead = (devState <= NM_DEVICE_STATE_DISCONNECTED);
        IpFamilyCache newCache;
        NMActiveConnection* conn = skipRead ? nullptr : nm_device_get_active_connection(device);
        if (conn) {
            /* autoconfig: method "auto" or "dhcp" → true */
            NMConnection* nmConn = NM_CONNECTION(nm_active_connection_get_connection(conn));
            if (nmConn) {
                NMSettingIPConfig* ipSetting = isIPv6
                    ? NM_SETTING_IP_CONFIG(nm_connection_get_setting_ip6_config(nmConn))
                    : NM_SETTING_IP_CONFIG(nm_connection_get_setting_ip4_config(nmConn));
                if (ipSetting) {
                    const char* method = nm_setting_ip_config_get_method(ipSetting);
                    newCache.autoconfig = method &&
                        (g_strcmp0(method, "auto") == 0 || g_strcmp0(method, "dhcp") == 0);
                }
            }
        }

        /* IP config read is device-level and does not require an active connection. */
        NMIPConfig* ipConfig = skipRead ? nullptr
            : (isIPv6 ? nm_device_get_ip6_config(device)
                      : nm_device_get_ip4_config(device));

        if (ipConfig) {
            GPtrArray* ipAddresses = nm_ip_config_get_addresses(ipConfig);
            std::string macAddr;
            if (isIPv6) {
                const char* hw = nm_device_get_hw_address(device);
                if (hw) macAddr = hw;
            }
            if (ipAddresses) {
                for (guint i = 0; i < ipAddresses->len; i++) {
                    NMIPAddress* addr = (NMIPAddress*)g_ptr_array_index(ipAddresses, i);
                    if (!addr) continue;
                    const char* addrStr = nm_ip_address_get_address(addr);
                    if (!addrStr) continue;
                    std::string addrString = addrStr;
                    uint32_t prefix = nm_ip_address_get_prefix(addr);
                    if (isIPv6) {
                        if (isIPv6LinkLocal(addrString)) {
                            newCache.linkLocalAddresses.insert(std::move(addrString));
                        } else if (isIPv6ULA(addrString)) {
                            newCache.uniqueLocalAddresses.insert(addrString);
                        } else {
                            GlobalAddressType type = (!macAddr.empty() && isIPv6MacBased(addrString, macAddr))
                                ? ADDR_GLOBAL_MAC_BASED : ADDR_GLOBAL;
                            newCache.globalAddresses.emplace(addrString, GlobalAddressInfo{prefix, type});
                        }
                    } else {
                        if (isIPv4LinkLocal(addrString)) {
                            newCache.linkLocalAddresses.insert(addrString);
                        } else {
                            newCache.globalAddresses.emplace(addrString, GlobalAddressInfo{prefix, ADDR_GLOBAL});
                        }
                    }
                }
            }

            const char* gw = nm_ip_config_get_gateway(ipConfig);
            if (gw) newCache.gateway = gw;

            const char* const* dnsArr = nm_ip_config_get_nameservers(ipConfig);
            if (dnsArr && dnsArr[0]) {
                newCache.primarydns = dnsArr[0];
                if (dnsArr[1]) newCache.secondarydns = dnsArr[1];
            }

            NMDhcpConfig* dhcpConfig = isIPv6
                ? nm_device_get_dhcp6_config(device)
                : nm_device_get_dhcp4_config(device);
            if (dhcpConfig) {
                const char* server = nm_dhcp_config_get_one_option(dhcpConfig, "dhcp_server_identifier");
                if (server) newCache.dhcpserver = server;
            }

            newCache.valid = true;
        }

        /* Swap new snapshot into instance cache; collect old global address keys for diff. */
        std::set<std::string> newKeys;
        for (const auto& address : newCache.globalAddresses) {
            newKeys.insert(address.first);
        }

        std::string family = isIPv6 ? "IPv6" : "IPv4";
        const bool routeReady = newCache.valid
            && !newCache.globalAddresses.empty()
            && !newCache.gateway.empty()
            && !newCache.primarydns.empty();
        Exchange::INetworkManager::IPAddress routeAddress;
        if (routeReady) {
            routeAddress = newCache.toIPAddress();
            routeAddress.ipversion = family;
        }

        std::set<std::string> oldKeys = _instance->swapIpCache(
            ifname, family, std::move(newCache));

        /* Emit address acquired/lost events from global-address key diff (outside the lock). */
        for (const auto& key : newKeys) {
            if (oldKeys.find(key) == oldKeys.end()) {
                _instance->ReportIPAddressChange(ifname, family, key, Exchange::INetworkManager::IP_ACQUIRED);
            }
        }
        for (const auto& key : oldKeys) {
            if (newKeys.find(key) == newKeys.end()) {
                _instance->ReportIPAddressChange(ifname, family, key, Exchange::INetworkManager::IP_LOST);
            }
        }

        /* Coalesced "route ready" event: emit once address + gateway + primary DNS
           are all populated for this family. The notify::addresses /
           notify::gateway / notify::nameservers subscriptions on NMIPConfig all
           funnel here, so a single emission per snapshot covers all three.
           Each family emits independently — dual-stack consumers will see one
           event per family. */
        if (routeReady) {
            _instance->ReportRouteChange(ifname, family, routeAddress);
        }
    }

    static void ip4ChangedCb(NMIPConfig *ipConfig, GParamSpec *pspec, gpointer userData)
    {
        NMDevice *device = (NMDevice*)userData;
        if (!device || !NM_IS_DEVICE(device)) return;
        refreshIpFamilyCache(device, false);
    }

    static void ip6ChangedCb(NMIPConfig *ipConfig, GParamSpec *pspec, gpointer userData)
    {
        NMDevice *device = (NMDevice*)userData;
        if (!device || !NM_IS_DEVICE(device)) return;
        refreshIpFamilyCache(device, true);
    }

    /* Called when DHCP options change mid-lease (e.g. renewed with different server/options). */
    static void dhcp4OptionsCb(NMDhcpConfig *dhcpConfig, GParamSpec *pspec, gpointer userData)
    {
        NMDevice *device = (NMDevice*)userData;
        if (!device || !NM_IS_DEVICE(device)) return;
        refreshIpFamilyCache(device, false);
    }

    static void dhcp6OptionsCb(NMDhcpConfig *dhcpConfig, GParamSpec *pspec, gpointer userData)
    {
        NMDevice *device = (NMDevice*)userData;
        if (!device || !NM_IS_DEVICE(device)) return;
        refreshIpFamilyCache(device, true);
    }

    /* Called when the ip4-config or ip6-config object on a device is replaced
       (e.g. after reconnect).  Re-attaches notify handlers to the new object. */
    static void ip4ConfigChangedCb(NMDevice *device, GParamSpec *pspec, gpointer userData)
    {
        if (!device || !NM_IS_DEVICE(device)) return;
        NMIPConfig* ipv4Config = nm_device_get_ip4_config(device);
        if (ipv4Config) {
            g_signal_handlers_disconnect_by_func(ipv4Config, (gpointer)ip4ChangedCb, device);
            g_signal_connect(ipv4Config, "notify::addresses",   G_CALLBACK(ip4ChangedCb), device);
            g_signal_connect(ipv4Config, "notify::gateway",     G_CALLBACK(ip4ChangedCb), device);
            g_signal_connect(ipv4Config, "notify::nameservers", G_CALLBACK(ip4ChangedCb), device);
        }
        /* Re-attach DHCP options handler to the (possibly new) DHCP config object. */
        NMDhcpConfig* dhcp4 = nm_device_get_dhcp4_config(device);
        if (dhcp4) {
            g_signal_handlers_disconnect_by_func(dhcp4, (gpointer)dhcp4OptionsCb, device);
            g_signal_connect(dhcp4, "notify::options", G_CALLBACK(dhcp4OptionsCb), device);
        }
        refreshIpFamilyCache(device, false);
    }

    static void ip6ConfigChangedCb(NMDevice *device, GParamSpec *pspec, gpointer userData)
    {
        if (!device || !NM_IS_DEVICE(device)) return;
        NMIPConfig* ipv6Config = nm_device_get_ip6_config(device);
        if (ipv6Config) {
            g_signal_handlers_disconnect_by_func(ipv6Config, (gpointer)ip6ChangedCb, device);
            g_signal_connect(ipv6Config, "notify::addresses",   G_CALLBACK(ip6ChangedCb), device);
            g_signal_connect(ipv6Config, "notify::gateway",     G_CALLBACK(ip6ChangedCb), device);
            g_signal_connect(ipv6Config, "notify::nameservers", G_CALLBACK(ip6ChangedCb), device);
        }
        /* Re-attach DHCP options handler to the (possibly new) DHCP config object. */
        NMDhcpConfig* dhcp6 = nm_device_get_dhcp6_config(device);
        if (dhcp6) {
            g_signal_handlers_disconnect_by_func(dhcp6, (gpointer)dhcp6OptionsCb, device);
            g_signal_connect(dhcp6, "notify::options", G_CALLBACK(dhcp6OptionsCb), device);
        }
        refreshIpFamilyCache(device, true);
    }

    void GnomeNetworkManagerEvents::deviceStateChangeCb(NMDevice *device, GParamSpec *pspec, NMEvents *nmEvents)
    {
        static bool isEthDisabled = false;
        static bool isWlanDisabled = false;
        if(device == nullptr)
            return;
        NMDeviceState deviceState;
        deviceState = nm_device_get_state(device);
        const char* iface = nm_device_get_iface(device);
        if (!iface) return;
        std::string ifname = iface;
        NMDeviceStateReason reason = nm_device_get_state_reason(device);
        updateInterfaceStateCache(ifname, deviceState, nm_device_get_hw_address(device));
        if(ifname == nmUtils::wlanIface())
        {
            if(!NM_IS_DEVICE_WIFI(device)) {
                NMLOG_FATAL("not a wifi device !");
                return;
            }
            /* Refresh before dispatching onWIFIStateChanged so a client reacting to
               the event reads the new state from GetWifiState / GetConnectedSSID. */
            refreshWifiConnCache(device);
            std::string wifiState;
            /* SSID NM is activating (pairing/connecting); empty once the activation is torn down */
            std::string attemptingSSID = "";
            if(NMActiveConnection *wifiActiveConn = nm_device_get_active_connection(device))
            {
                const char* connId = nm_active_connection_get_id(wifiActiveConn);
                if(connId != NULL)
                    attemptingSSID = connId;
            }
            switch (reason)
            {
                case NM_DEVICE_STATE_REASON_SUPPLICANT_AVAILABLE:
                    wifiState = "WIFI_STATE_UNINSTALLED";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_UNINSTALLED, attemptingSSID);
                    break;
                case NM_DEVICE_STATE_REASON_SSID_NOT_FOUND:
                    wifiState = "WIFI_STATE_SSID_NOT_FOUND";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_SSID_NOT_FOUND, attemptingSSID);
                    break;
                case NM_DEVICE_STATE_REASON_SUPPLICANT_TIMEOUT:         // supplicant took too long to authenticate
                case NM_DEVICE_STATE_REASON_NO_SECRETS:
                    wifiState = "WIFI_STATE_AUTHENTICATION_FAILED";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_AUTHENTICATION_FAILED, attemptingSSID);
                    break;
                case NM_DEVICE_STATE_REASON_SUPPLICANT_FAILED:          //  802.1x supplicant failed
                    wifiState = "WIFI_STATE_ERROR";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_ERROR, attemptingSSID);
                    break;
                case NM_DEVICE_STATE_REASON_SUPPLICANT_CONFIG_FAILED:   // 802.1x supplicant configuration failed
                    wifiState = "WIFI_STATE_CONNECTION_INTERRUPTED";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTION_INTERRUPTED, attemptingSSID);
                    break;
                case NM_DEVICE_STATE_REASON_SUPPLICANT_DISCONNECT:      // 802.1x supplicant disconnected
                    wifiState = "WIFI_STATE_INVALID_CREDENTIALS";
                    GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_INVALID_CREDENTIALS, attemptingSSID);
                    break;
                default:
                {
                    switch (deviceState)
                    {
                    case NM_DEVICE_STATE_UNKNOWN:
                        wifiState = "WIFI_STATE_UNINSTALLED";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_UNINSTALLED, attemptingSSID);
                        refreshIpFamilyCache(device, false);
                        refreshIpFamilyCache(device, true);
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_REMOVED, nmUtils::wlanIface());
                        break;
                    case NM_DEVICE_STATE_UNMANAGED:
                        wifiState = "WIFI_STATE_DISABLED";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_DISABLED, attemptingSSID);
                        refreshIpFamilyCache(device, false);
                        refreshIpFamilyCache(device, true);
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_REMOVED, nmUtils::wlanIface());
                        isWlanDisabled = true;
                        break;
                    case NM_DEVICE_STATE_UNAVAILABLE:
                    case NM_DEVICE_STATE_DISCONNECTED:
                        wifiState = "WIFI_STATE_DISCONNECTED";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_DISCONNECTED, std::move(attemptingSSID));
                        refreshIpFamilyCache(device, false);
                        refreshIpFamilyCache(device, true);
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_LINK_DOWN, nmUtils::wlanIface());
                        break;
                    case NM_DEVICE_STATE_PREPARE:
                        wifiState = "WIFI_STATE_PAIRING";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_PAIRING, attemptingSSID);
                        break;
                    case NM_DEVICE_STATE_CONFIG:
                        wifiState = "WIFI_STATE_CONNECTING";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTING, attemptingSSID);
                        break;
                    case NM_DEVICE_STATE_IP_CONFIG:
                        wifiState = "NM_DEVICE_STATE_IP_CONFIG";
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_LINK_UP, nmUtils::wlanIface());
                        break;
                    case NM_DEVICE_STATE_IP_CHECK:
                        wifiState = "NM_DEVICE_STATE_IP_CHECK";
                        //GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ACQUIRING_IP, nmUtils::wlanIface());
                        break;
                    case NM_DEVICE_STATE_SECONDARIES:
                        wifiState = "NM_DEVICE_STATE_SECONDARIES";
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ACQUIRING_IP, nmUtils::wlanIface());
                        break;
                    case NM_DEVICE_STATE_ACTIVATED:
                        wifiState = "WIFI_STATE_CONNECTED";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTED, attemptingSSID);
#if USE_TELEMETRY
                        {
                            static std::string lastWlanGatewayMac;
                            std::string gatewayMac = nmUtils::getGatewayMacAddress(device);
                            if (!gatewayMac.empty() && lastWlanGatewayMac != gatewayMac) {
                                lastWlanGatewayMac = gatewayMac;
                                NMLOG_INFO("NM_WIFI_GW_MAC = %s", gatewayMac.c_str());
                                if (_instance != nullptr)
                                {
                                    _instance->logTelemetry("NM_WIFI_GW_MAC", gatewayMac);
                                }
                            }
                        }
#endif
                        break;
                    case NM_DEVICE_STATE_DEACTIVATING:
                        wifiState = "WIFI_STATE_CONNECTION_LOST";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTION_LOST, attemptingSSID);
                        break;
                    case NM_DEVICE_STATE_FAILED:
                        wifiState = "WIFI_STATE_CONNECTION_FAILED";
                        GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTION_FAILED, attemptingSSID);
                        break;
					case NM_DEVICE_STATE_NEED_AUTH:
						//GnomeNetworkManagerEvents::onWIFIStateChanged(Exchange::INetworkManager::WIFI_STATE_CONNECTION_INTERRUPTED);
						//wifiState = "WIFI_STATE_CONNECTION_INTERRUPTED";
						break;
                    default:
                        wifiState = "Un handiled: " ;
                        wifiState += std::to_string(deviceState);
                    }

                    if(isWlanDisabled && deviceState > NM_DEVICE_STATE_UNMANAGED)
                    {
                        isWlanDisabled = false;
                        GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ADDED, nmUtils::wlanIface());
                    }

                    break;
                }
            }
            NMLOG_INFO("wifi state: %s; reason: %d", wifiState.c_str(), static_cast<int>(reason));
        }
        else if(ifname == nmUtils::ethIface())
        {
            switch (deviceState)
            {
                case NM_DEVICE_STATE_UNKNOWN:
                case NM_DEVICE_STATE_UNMANAGED:
                    refreshIpFamilyCache(device, false);
                    refreshIpFamilyCache(device, true);
                    GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_REMOVED, nmUtils::ethIface());
                    isEthDisabled = true;
                    break;
                case NM_DEVICE_STATE_UNAVAILABLE:
                case NM_DEVICE_STATE_DISCONNECTED:
                    refreshIpFamilyCache(device, false);
                    refreshIpFamilyCache(device, true);
                    GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_LINK_DOWN, nmUtils::ethIface());
                break;
                case NM_DEVICE_STATE_PREPARE:
                    GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_LINK_UP, nmUtils::ethIface());
                break;
                case NM_DEVICE_STATE_IP_CONFIG:
                    GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ACQUIRING_IP, nmUtils::ethIface());
                break;
                case NM_DEVICE_STATE_ACTIVATED:
#if USE_TELEMETRY
                    {
                        static std::string lastEthGatewayMac;
                        std::string gatewayMac = nmUtils::getGatewayMacAddress(device);
                        if (!gatewayMac.empty() && lastEthGatewayMac != gatewayMac) {
                            lastEthGatewayMac = gatewayMac;
                            NMLOG_INFO("NM_ETHERNET_GW_MAC = %s", gatewayMac.c_str());
                            if (_instance != nullptr)
                                _instance->logTelemetry("NM_ETHERNET_GW_MAC", gatewayMac);
                        }
                    }
#endif
                break;
                case NM_DEVICE_STATE_NEED_AUTH:
                case NM_DEVICE_STATE_SECONDARIES:
                case NM_DEVICE_STATE_DEACTIVATING:
                default:
                    NMLOG_WARNING("Unhandiled state change %d", deviceState);
            }

            /*
            * Post interface added event:
            * When the Ethernet interface is removed, its state goes to UNKNOWN or UNMANAGED.
            * normaly interface is always up and we are not removing it
            */
            if(isEthDisabled && deviceState > NM_DEVICE_STATE_UNMANAGED)
            {
                isEthDisabled = false;
                GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ADDED, nmUtils::ethIface());
            }

            NMLOG_INFO("eth0 state: %d; reason: %d", static_cast<int>(deviceState), static_cast<int>(reason));
        }
    }

    static void deviceAddedCB(NMClient *client, NMDevice *device, NMEvents *nmEvents)
    {
        if( ((device != NULL) && NM_IS_DEVICE(device)) )
        {
            const char* iface = nm_device_get_iface(device);
            if (!iface) return;
            std::string ifname = iface;
            if(ifname == nmUtils::wlanIface()) {
                /* Seed the WiFi snapshot before INTERFACE_ADDED so a client reacting
                   to the event reads the new device from GetWifiState / GetConnectedSSID. */
                GnomeNetworkManagerEvents::startWifiConnTracking(device);
                GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ADDED, nmUtils::wlanIface());
                NMLOG_INFO("WIFI device added: %s", ifname.c_str());
            }
            else if(ifname == nmUtils::ethIface()) {
                GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_ADDED, nmUtils::ethIface());
                NMLOG_INFO("ETHERNET device added: %s", ifname.c_str());
            }

            /* ip events added only for eth0 and wlan0 */
            if(ifname == nmUtils::ethIface() || ifname == nmUtils::wlanIface())
            {
                GnomeNetworkManagerEvents::updateInterfaceStateCache(ifname, nm_device_get_state(device), nm_device_get_hw_address(device));
                g_signal_connect(device, "notify::" NM_DEVICE_STATE, G_CALLBACK(GnomeNetworkManagerEvents::deviceStateChangeCb), nmEvents);
                g_signal_connect(device, "notify::ip4-config", G_CALLBACK(ip4ConfigChangedCb), nmEvents);
                g_signal_connect(device, "notify::ip6-config", G_CALLBACK(ip6ConfigChangedCb), nmEvents);
                NMIPConfig *ipv4Config = nm_device_get_ip4_config(device);
                NMIPConfig *ipv6Config = nm_device_get_ip6_config(device);
                if (ipv4Config) {
                    g_signal_connect(ipv4Config, "notify::addresses",   G_CALLBACK(ip4ChangedCb), device);
                    g_signal_connect(ipv4Config, "notify::gateway",     G_CALLBACK(ip4ChangedCb), device);
                    g_signal_connect(ipv4Config, "notify::nameservers", G_CALLBACK(ip4ChangedCb), device);
                }

                if (ipv6Config) {
                    g_signal_connect(ipv6Config, "notify::addresses",   G_CALLBACK(ip6ChangedCb), device);
                    g_signal_connect(ipv6Config, "notify::gateway",     G_CALLBACK(ip6ChangedCb), device);
                    g_signal_connect(ipv6Config, "notify::nameservers", G_CALLBACK(ip6ChangedCb), device);
                }

                /* Subscribe to DHCP option changes so dhcpserver stays current mid-lease. */
                NMDhcpConfig* dhcp4Added = nm_device_get_dhcp4_config(device);
                NMDhcpConfig* dhcp6Added = nm_device_get_dhcp6_config(device);
                if (dhcp4Added)
                    g_signal_connect(dhcp4Added, "notify::options", G_CALLBACK(dhcp4OptionsCb), device);
                if (dhcp6Added)
                    g_signal_connect(dhcp6Added, "notify::options", G_CALLBACK(dhcp6OptionsCb), device);

                /* Seed the IP cache so GetIPSettings works immediately if the
                   device already has an address (e.g. hotplug in activated state). */
                refreshIpFamilyCache(device, false);
                refreshIpFamilyCache(device, true);

                if (NM_IS_DEVICE_WIFI(device))
                {
                    // Register signal handler for WiFi scanning events to detect when scan operations complete
                    nmEvents->wifiDevice = NM_DEVICE_WIFI(device);
                    NMLOG_INFO("WIFI device added, adding signal handler for last-scan");
                    g_signal_connect(nmEvents->wifiDevice, "notify::" NM_DEVICE_WIFI_LAST_SCAN, G_CALLBACK(GnomeNetworkManagerEvents::onAvailableSSIDsCb), nmEvents);
                }
            }
        }
        else
            NMLOG_DEBUG("device error null");
    }

    static void deviceRemovedCB(NMClient *client, NMDevice *device, NMEvents *nmEvents)
    {
        if( ((device != NULL) && NM_IS_DEVICE(device)) )
        {
            const char* iface = nm_device_get_iface(device);
            if (!iface) return;
            std::string ifname = iface;
            if(ifname == nmUtils::wlanIface()) {
                GnomeNetworkManagerEvents::stopWifiConnTracking();
                GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_REMOVED, nmUtils::wlanIface());
                NMLOG_INFO("WIFI device removed: %s", ifname.c_str());
            }
            else if(ifname == nmUtils::ethIface()) {
                GnomeNetworkManagerEvents::onInterfaceStateChangeCb(Exchange::INetworkManager::INTERFACE_REMOVED, nmUtils::ethIface());
                NMLOG_INFO("ETHERNET device removed: %s", ifname.c_str());
            }
            else {
                return; // not a tracked interface
            }

            /* Device is gone: drop it from the cache so the reads omit it
               (matches the original live-device-list behaviour). */
            GnomeNetworkManagerEvents::removeInterfaceStateCache(ifname);

            /* Disconnect all device-level signals (state, ip4/ip6-config changes). */
            g_signal_handlers_disconnect_by_data(device, nmEvents);

            /* Disconnect IP config property signals (addresses, gateway, nameservers). */
            NMIPConfig *ipv4Config = nm_device_get_ip4_config(device);
            NMIPConfig *ipv6Config = nm_device_get_ip6_config(device);
            if (ipv4Config)
                g_signal_handlers_disconnect_by_func(ipv4Config, (gpointer)ip4ChangedCb, device);
            if (ipv6Config)
                g_signal_handlers_disconnect_by_func(ipv6Config, (gpointer)ip6ChangedCb, device);

            /* Disconnect DHCP option signals. */
            NMDhcpConfig* dhcp4 = nm_device_get_dhcp4_config(device);
            NMDhcpConfig* dhcp6 = nm_device_get_dhcp6_config(device);
            if (dhcp4)
                g_signal_handlers_disconnect_by_func(dhcp4, (gpointer)dhcp4OptionsCb, device);
            if (dhcp6)
                g_signal_handlers_disconnect_by_func(dhcp6, (gpointer)dhcp6OptionsCb, device);

            /* Clear IP cache for the removed device (emits IP_LOST for any cached addresses). */
            if (_instance) {
                for (const char* family : {"IPv4", "IPv6"}) {
                    IpFamilyCache empty;
                    std::set<std::string> oldKeys = _instance->swapIpCache(ifname, family, std::move(empty));
                    for (const auto& key : oldKeys) {
                        _instance->ReportIPAddressChange(ifname, family, key, Exchange::INetworkManager::IP_LOST);
                    }
                }
            }
        }

        //     guint disconnected_count = g_signal_handlers_disconnect_matched( _nmEventInstance->activeConn,
        //                                                                     G_SIGNAL_MATCH_FUNC,
        //                                                                     0, 0, NULL,
        //                                                                     (gpointer)onActiveConnectionStateChanged,
        //                                                                     NULL );
        //     NMLOG_ERROR("Disconnected %u signal handlers\n", disconnected_count);
    }

    static void clientStateChangedCb (NMClient *client, GParamSpec *pspec, gpointer user_data)
    {

        switch (nm_client_get_state (client)) {
        case NM_STATE_DISCONNECTED:
            NMLOG_WARNING("internet connection down");
            break;
        case NM_STATE_CONNECTED_GLOBAL:
            NMLOG_DEBUG("global internet connection success");
            break;
        default:
            break;
	    }
    }

    static void managerRunningCb (NMClient *client, GParamSpec *pspec, gpointer user_data)
    {
        if (nm_client_get_nm_running (client)) {
            NMLOG_INFO("network manager daemon is running");
        } else {
            NMLOG_FATAL("network manager daemon not running !");
            // TODO  check need any client reconnection or not ?
        }
    }

    static gboolean quitEventLoop(gpointer loop)
    {
        g_main_loop_quit(static_cast<GMainLoop *>(loop));
        return G_SOURCE_REMOVE;
    }

    static void releaseClient(NMClient *&client, GMainLoop *loop, GMainContext *context)
    {
        GObject *busyWatcher = nm_client_get_context_busy_watcher(client);
        g_object_add_weak_pointer(busyWatcher, reinterpret_cast<gpointer *>(&busyWatcher));
        g_clear_object(&client);
        while (busyWatcher)
            g_main_context_iteration(context, TRUE);
        if (loop)
            g_main_loop_unref(loop);
        g_main_context_unref(context);
    }

    void* GnomeNetworkManagerEvents::networkMangerEventMonitor(void *arg)
    {
        GError *error = nullptr;
        if(arg == nullptr)
        {
            NMLOG_FATAL("function argument error: nm event monitor failed");
            return nullptr;
        }

        GnomeNetworkManagerEvents *monitor = static_cast<GnomeNetworkManagerEvents *>(arg);

        NMEvents *nmEvents = &monitor->nmEvents;
        GMainContext *context = g_main_context_new();
        if (context == nullptr) {
            NMLOG_FATAL("Failed to create GMainContext");
            return nullptr;
        }

        g_main_context_push_thread_default(context);
        nmEvents->client = nm_client_new(NULL, &error);
        g_main_context_pop_thread_default(context);
        if (nmEvents->client == nullptr || error != nullptr) {
            NMLOG_ERROR("Could not connect to NetworkManager: %s", error ? error->message : "unknown error");
            if (error)
                g_error_free(error);
            g_clear_object(&nmEvents->client);
            g_main_context_unref(context);
            monitor->isEventThrdActive = false;
            return nullptr;
        }

        GMainLoop *loop = g_main_loop_new(context, FALSE);
        if (loop == nullptr) {
            NMLOG_FATAL("GMain loop failed Fatal Error: Event will not work");
            monitor->isEventThrdActive = false;
            releaseClient(nmEvents->client, loop, context);
            return nullptr;
        }

        _nmEventInstance = monitor;

        NMLOG_INFO("libnm client connection success version: %s", nm_client_get_version(nmEvents->client));
        primaryConnectionCb(nmEvents->client, NULL, nmEvents);
        g_signal_connect (nmEvents->client, "notify::" NM_CLIENT_NM_RUNNING,G_CALLBACK (managerRunningCb), nmEvents);
        g_signal_connect(nmEvents->client, "notify::" NM_CLIENT_STATE, G_CALLBACK (clientStateChangedCb),nmEvents);
        g_signal_connect(nmEvents->client, "notify::" NM_CLIENT_PRIMARY_CONNECTION, G_CALLBACK(primaryConnectionCb), nmEvents);
        const GPtrArray *connections = nm_client_get_connections(nmEvents->client);
        if (connections != nullptr && connections->len > 0) {
            std::lock_guard<std::mutex> hostnameLock(hostnameMutex);
            NMLOG_INFO("hostname lock acquired: startup hostname update");
            const std::string hostname = resolveHostname();
            for (guint index = 0; index < connections->len; ++index)
                checkAndSetHostname(NM_REMOTE_CONNECTION(connections->pdata[index]), hostname);
        }
        g_signal_connect(nmEvents->client, NM_CLIENT_CONNECTION_ADDED, G_CALLBACK(connectionAddedCb), nmEvents);
        g_signal_connect(nmEvents->client, NM_CLIENT_CONNECTION_REMOVED, G_CALLBACK(connectionRemovedCb), nmEvents);

        const GPtrArray *devices = nullptr;
        devices = nm_client_get_devices(nmEvents->client);

        g_signal_connect(nmEvents->client, NM_CLIENT_DEVICE_ADDED, G_CALLBACK(deviceAddedCB), nmEvents);
        g_signal_connect(nmEvents->client, NM_CLIENT_DEVICE_REMOVED, G_CALLBACK(deviceRemovedCB), nmEvents);

        if(devices == nullptr)
        {
            NMLOG_ERROR("Failed to get device list.");
            monitor->cleanupSignalHandlers();
            _nmEventInstance = nullptr;
            releaseClient(nmEvents->client, loop, context);
            return nullptr;
        }

        for (u_int count = 0; count < devices->len; count++)
        {
            NMDevice *device = NM_DEVICE(g_ptr_array_index(devices, count));
            if( ((device != NULL) && NM_IS_DEVICE(device)) )
            {
                const char* iface = nm_device_get_iface(device);
                if (!iface) continue;
                std::string ifname = iface;
                if((ifname == nmUtils::ethIface()) || (ifname == nmUtils::wlanIface()))
                {
                    NMDeviceState devState =  nm_device_get_state(device);
                    GnomeNetworkManagerEvents::updateInterfaceStateCache(ifname, devState, nm_device_get_hw_address(device));
                    /* Seed the WiFi connection snapshot whatever the device state. */
                    if (ifname == nmUtils::wlanIface())
                        GnomeNetworkManagerEvents::startWifiConnTracking(device);

                    if(devState > NM_DEVICE_STATE_DISCONNECTED && devState <= NM_DEVICE_STATE_ACTIVATED)
                    {
                        // posting device state change event if interface already connected
                        GnomeNetworkManagerEvents::deviceStateChangeCb(device, nullptr, nullptr);
                    }

                    /* Register device state change event */
                    g_signal_connect(device, "notify::" NM_DEVICE_STATE, G_CALLBACK(GnomeNetworkManagerEvents::deviceStateChangeCb), nmEvents);
                    g_signal_connect(device, "notify::ip4-config", G_CALLBACK(ip4ConfigChangedCb), nmEvents);
                    g_signal_connect(device, "notify::ip6-config", G_CALLBACK(ip6ConfigChangedCb), nmEvents);
                    if(NM_IS_DEVICE_WIFI(device)) {
                        nmEvents->wifiDevice = NM_DEVICE_WIFI(device);
                        g_signal_connect(nmEvents->wifiDevice, "notify::" NM_DEVICE_WIFI_LAST_SCAN, G_CALLBACK(GnomeNetworkManagerEvents::onAvailableSSIDsCb), nmEvents);
                    }

                    NMIPConfig *ipv4Config = nm_device_get_ip4_config(device);
                    NMIPConfig *ipv6Config = nm_device_get_ip6_config(device);
                    if (ipv4Config) {
                        g_signal_connect(ipv4Config, "notify::addresses",   G_CALLBACK(ip4ChangedCb), device);
                        g_signal_connect(ipv4Config, "notify::gateway",     G_CALLBACK(ip4ChangedCb), device);
                        g_signal_connect(ipv4Config, "notify::nameservers", G_CALLBACK(ip4ChangedCb), device);
                    }
                    else
                        NMLOG_WARNING("IPv4 config is null for device: %s, No IPv4 monitor", ifname.c_str());

                    if (ipv6Config) {
                        g_signal_connect(ipv6Config, "notify::addresses",   G_CALLBACK(ip6ChangedCb), device);
                        g_signal_connect(ipv6Config, "notify::gateway",     G_CALLBACK(ip6ChangedCb), device);
                        g_signal_connect(ipv6Config, "notify::nameservers", G_CALLBACK(ip6ChangedCb), device);
                    }
                    else
                        NMLOG_WARNING("IPv6 config is null for device: %s, No IPv6 monitor", ifname.c_str());

                    /* Subscribe to DHCP option changes so dhcpserver stays current mid-lease. */
                    NMDhcpConfig* dhcp4Init = nm_device_get_dhcp4_config(device);
                    NMDhcpConfig* dhcp6Init = nm_device_get_dhcp6_config(device);
                    if (dhcp4Init)
                        g_signal_connect(dhcp4Init, "notify::options", G_CALLBACK(dhcp4OptionsCb), device);
                    if (dhcp6Init)
                        g_signal_connect(dhcp6Init, "notify::options", G_CALLBACK(dhcp6OptionsCb), device);

                    /* Seed the IP cache from current state for already-connected devices. */
                    refreshIpFamilyCache(device, false);
                    refreshIpFamilyCache(device, true);
                }
                else
                    NMLOG_DEBUG("device type not eth/wifi %s", ifname.c_str());
            }
            else
                NMLOG_WARNING("device error null");
        }

        SecretAgent::getInstance();
        NMLOG_INFO("registered all networkmanager libnm events");
        {
            std::lock_guard<std::mutex> lock(monitor->loopMutex);
            nmEvents->loop = loop;
        }

        if (!monitor->stopRequested.load())
            g_main_loop_run(loop);
        // Clean up all signal handlers after thread has stopped
        {
            std::lock_guard<std::mutex> lock(monitor->loopMutex);
            nmEvents->loop = nullptr;
        }
        monitor->cleanupSignalHandlers();
        _nmEventInstance = nullptr;
        releaseClient(nmEvents->client, loop, context);
        return nullptr;
    }

    bool GnomeNetworkManagerEvents::startNetworkMangerEventMonitor()
    {
        NMLOG_DEBUG("starting gnome event monitor");
        if(!isEventThrdActive) {
            if (eventThrdID) {
                NMLOG_INFO("joining previous gnome event monitor thread");
                g_thread_join(eventThrdID);
                eventThrdID = nullptr;
            }
            isEventThrdActive = true;
            stopRequested.store(false);
            eventThrdID = g_thread_new("nm_event_thrd", GnomeNetworkManagerEvents::networkMangerEventMonitor, this);
        }
        return true;
    }

    void GnomeNetworkManagerEvents::stopNetworkMangerEventMonitor()
    {
        if (eventThrdID == nullptr) {
            NMLOG_INFO("gnome event monitor thread not started");
            return;
        }
        stopRequested.store(true);
        {
            std::lock_guard<std::mutex> lock(loopMutex);
            if (nmEvents.loop != nullptr) {
                GSource *source = g_idle_source_new();
                g_source_set_callback(source, quitEventLoop, nmEvents.loop, nullptr);
                g_source_attach(source, g_main_loop_get_context(nmEvents.loop));
                g_source_unref(source);
            }
        }

        if (eventThrdID) {
            NMLOG_INFO("gnome event monitor stopping..");
            g_thread_join(eventThrdID);  // Wait for the thread to finish
            eventThrdID = nullptr;  // Reset the thread ID
            NMLOG_WARNING("gnome event monitor stopped");
        }
        isEventThrdActive = false;
    }

    void GnomeNetworkManagerEvents::cleanupSignalHandlers()
    {
        if(nmEvents.client == nullptr) {
            return; // Already cleaned up
        }

        NMLOG_DEBUG("Cleaning up signal handlers");

        // Disconnect all client signals
        g_signal_handlers_disconnect_by_data(nmEvents.client, &nmEvents);

        // Clean up device signals
        const GPtrArray *devices = nm_client_get_devices(nmEvents.client);
        if (devices) {
            for (guint i = 0; i < devices->len; i++) {
                NMDevice *device = NM_DEVICE(g_ptr_array_index(devices, i));
                if (device && NM_IS_DEVICE(device)) {
                    g_signal_handlers_disconnect_by_data(device, &nmEvents);

                    // Clean up IP config signals
                    NMIPConfig *ipv4Config = nm_device_get_ip4_config(device);
                    NMIPConfig *ipv6Config = nm_device_get_ip6_config(device);
                    if (ipv4Config) {
                        g_signal_handlers_disconnect_by_func(ipv4Config, (gpointer)ip4ChangedCb, device);
                    }
                    if (ipv6Config) {
                        g_signal_handlers_disconnect_by_func(ipv6Config, (gpointer)ip6ChangedCb, device);
                    }

                    // Clean up DHCP option signals
                    NMDhcpConfig* dhcp4 = nm_device_get_dhcp4_config(device);
                    NMDhcpConfig* dhcp6 = nm_device_get_dhcp6_config(device);
                    if (dhcp4)
                        g_signal_handlers_disconnect_by_func(dhcp4, (gpointer)dhcp4OptionsCb, device);
                    if (dhcp6)
                        g_signal_handlers_disconnect_by_func(dhcp6, (gpointer)dhcp6OptionsCb, device);
                }
            }
        }

        stopWifiConnTracking();

        NMLOG_DEBUG("Signal handlers cleanup complete");
    }

    GnomeNetworkManagerEvents::~GnomeNetworkManagerEvents()
    {
        NMLOG_INFO("~GnomeNetworkManagerEvents");
        stopNetworkMangerEventMonitor();
    }

    GnomeNetworkManagerEvents* GnomeNetworkManagerEvents::getInstance()
    {
        static GnomeNetworkManagerEvents instance;
        return &instance;
    }

    GnomeNetworkManagerEvents::GnomeNetworkManagerEvents()
    {
        NMLOG_DEBUG("GnomeNetworkManagerEvents");
        eventThrdID = nullptr;
        isEventThrdActive = false;
        doScanNotify = false;
    }

    /* Gnome networkmanger new events */

    void GnomeNetworkManagerEvents::onActiveInterfaceChangeCb(std::string newIface)
    {
        static std::string oldIface = "Unknown";

        if(oldIface != newIface)
        {
            if(_instance != nullptr)
                _instance->ReportActiveInterfaceChange(oldIface, newIface);
            NMLOG_INFO("old interface - %s new interface - %s", oldIface.c_str(), newIface.c_str());
            oldIface = newIface;

            /* Default-route owner changed (e.g. eth0↔wlan0 failover). The new primary
               already has its IP/gateway/DNS in the cache from prior refreshIpFamilyCache,
               so emit a coalesced route-ready event for both families — ReportRouteChange
               is a no-op for whichever family isn't fully populated. */
            if (_instance != nullptr && !newIface.empty() && newIface != "Unknown") {
                _instance->ReportRouteChange(newIface, "IPv4");
                _instance->ReportRouteChange(newIface, "IPv6");
            }
        }
    }

    void GnomeNetworkManagerEvents::onInterfaceStateChangeCb(uint8_t newState, std::string iface)
    {
        std::string state {};
        switch (newState)
        {
            case Exchange::INetworkManager::INTERFACE_ADDED:
                state = "INTERFACE_ADDED";
                break;
            case Exchange::INetworkManager::INTERFACE_LINK_UP:
                state = "INTERFACE_LINK_UP";
                break;
            case Exchange::INetworkManager::INTERFACE_LINK_DOWN:
                state = "INTERFACE_LINK_DOWN";
                break;
            case Exchange::INetworkManager::INTERFACE_ACQUIRING_IP:
                state = "INTERFACE_ACQUIRING_IP";
                break;
            case Exchange::INetworkManager::INTERFACE_REMOVED:
                state = "INTERFACE_REMOVED";
                break;
            case Exchange::INetworkManager::INTERFACE_DISABLED:
                state = "INTERFACE_DISABLED";
                break;
            default:
                state = "Unknown";
        }

        NMLOG_DEBUG("%s interface state changed - %s", iface.c_str(), state.c_str());
        if(_instance != nullptr && (iface == nmUtils::wlanIface() || iface == nmUtils::ethIface()))
            _instance->ReportInterfaceStateChange(static_cast<Exchange::INetworkManager::InterfaceState>(newState), std::move(iface));
    }

    void GnomeNetworkManagerEvents::onWIFIStateChanged(uint8_t state, std::string ssid)
    {
        if(_instance != nullptr)
        {
            _instance->ReportWiFiStateChange(static_cast<Exchange::INetworkManager::WiFiState>(state), ssid);
#ifdef ENABLE_MIGRATION_MFRMGR_SUPPORT
            // Handle WiFi state changes for MfrMgr integration
            NetworkManagerMfrManager* mfrManager = NetworkManagerMfrManager::getInstance();
            if(mfrManager != nullptr) {
                if(state == Exchange::INetworkManager::WIFI_STATE_CONNECTED)
                {
                    NMLOG_DEBUG("WiFi connected - triggering MfrMgr save");
                    mfrManager->saveWiFiSettingsToMfr();
                }
            }
#endif
        }
    }

    bool GnomeNetworkManagerEvents::apToJsonObject(NMAccessPoint *ap, JsonObject& ssidObj)
    {
         GBytes *ssid = NULL;
         int strength = 0;
         double freq;
         int security;
         guint32 flags, wpaFlags, rsnFlags, apFreq;
         if(ap == nullptr)
             return false;
         ssid = nm_access_point_get_ssid(ap);
         if (ssid)
         {
             char *ssidStr = nullptr;
             ssidStr = nm_utils_ssid_to_utf8((const guint8*)g_bytes_get_data(ssid, NULL), g_bytes_get_size(ssid));
             string ssidString = "---";
             if(ssidStr)
             {
                ssidString = ssidStr;
                free(ssidStr);
             }
             ssidObj["ssid"] = ssidString;
             const char *bssidPtr = nm_access_point_get_bssid(ap);
             std::string bssid = bssidPtr ? bssidPtr : "";
             if (!bssid.empty()) {
                 ssidObj["bssid"] = bssid;
             }
             else
             {
                NMLOG_WARNING("BSSID is null for SSID: %s", ssidString.c_str());
                ssidObj["bssid"] = "";
             }
             strength = nm_access_point_get_strength(ap);
             apFreq   = nm_access_point_get_frequency(ap);
             flags    = nm_access_point_get_flags(ap);
             wpaFlags = nm_access_point_get_wpa_flags(ap);
             rsnFlags = nm_access_point_get_rsn_flags(ap);
             freq = nmUtils::wifiFrequencyFromAp(apFreq);
             security = nmUtils::wifiSecurityModeFromAp(ssidString, flags, wpaFlags, rsnFlags, false);

             ssidObj["security"] = security;
             ssidObj["strength"] = nmUtils::convertPercentageToSignalStrength(strength);
             ssidObj["frequency"] = freq;
             return true;
         }
         // else
         //     NMLOG_DEBUG("hidden ssid found, bssid: %s", nm_access_point_get_bssid(ap));
         return false;
    }

    void GnomeNetworkManagerEvents::onAvailableSSIDsCb(NMDeviceWifi *wifiDevice, GParamSpec *pspec, gpointer userData)
    {
        if(!NM_IS_DEVICE_WIFI(wifiDevice))
        {
            NMLOG_ERROR("Not a wifi object ");
            return;
        }

        const GPtrArray *accessPoints = nm_device_wifi_get_access_points(wifiDevice);

        if (accessPoints == nullptr) {
            NMLOG_ERROR("scanning result No access points found !");
            _nmEventInstance->doScanNotify = false;
            return;
        }

        if(!_nmEventInstance->doScanNotify)
        {
            NMLOG_DEBUG("scan result received; notify disabled, skipping");
            return;
        }
        
        NMLOG_INFO("No of AP Available = %d", static_cast<int>(accessPoints->len));

        JsonArray ssidList = JsonArray();
        for (guint i = 0; i < accessPoints->len; i++)
        {
            JsonObject ssidObj{};
            NMAccessPoint *ap = static_cast<NMAccessPoint*>(accessPoints->pdata[i]);
            if(GnomeNetworkManagerEvents::apToJsonObject(ap, ssidObj))
                ssidList.Add(ssidObj);
        }

        if(_instance != nullptr) {
            _nmEventInstance->doScanNotify = false;
            _instance->ReportAvailableSSIDs(ssidList);
        }
    }

    void GnomeNetworkManagerEvents::setwifiScanOptions(bool doNotify)
    {
        doScanNotify.store(doNotify);
        if(!doScanNotify)
        {
            NMLOG_DEBUG("stop periodic wifi scan result notify");
        }
    }

    }   // Plugin
}   // WPEFramework
