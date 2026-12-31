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
#include <random>

#ifdef USE_CONNECTIVITYCHECKMGR
#include <strings.h>
#include "rfcapi.h"
#endif

namespace WPEFramework
{
    namespace Plugin
    {
        static Plugin::Metadata<Plugin::NetworkManager> metadata(
            // Version (Major, Minor, Patch)
            NETWORKMANAGER_MAJOR_VERSION, NETWORKMANAGER_MINOR_VERSION, NETWORKMANAGER_PATCH_VERSION,
            // Preconditions
            { subsystem::PLATFORM },
            // Terminations
            {},
            // Controls
            { subsystem::INTERNET }
        );

        NetworkManager::NetworkManager()
            : _connectionId(0),
              _service(nullptr),
              _networkManagerImpl(nullptr),
              _networkManager(nullptr),
              m_useConnectivityCheckMgr(false),
              _notification(this)
        {
        }

        NetworkManager::~NetworkManager()
        {
            // Don't do any work in the constructor - all tear down should be done in Deinitialize
        }

        /**
         * Initialise the plugin and register ourselves
         *
         * This should aim to be as fast as possible
         *
         * Even if we're running in Out Of Process mode, this will still run in the
         * main WPEFramework process - the new process is actually spawned from this method
         */
        const string NetworkManager::Initialize(PluginHost::IShell *service)
        {
            const auto tEntry = std::chrono::steady_clock::now();
            string message{};
            // Make sure everything is null as we expect
            ASSERT(_service == nullptr);
            ASSERT(_networkManager == nullptr);

            // Syslog Startup messages are always printed by default
            SYSLOG(Logging::Startup, (_T("Initializing NetworkManager")));
            NetworkManagerLogger::Init();
            // Register the Connection::Notification first. Do this before we start our actual plugin
            // in case something goes wrong or is disconnected - this way we know we're at least registered
            // for activate/deactivate events
            _service = service;
            _service->Register(&_notification);

            // Register ourselves in the PluginHost so other plugins know where to find us
            // If we are running out of process (as per our config file), this is what will actually spawn the WPEProcess process
            // which will run our plugin instance
            //
            // Ideally for large, complex plugins we would actually split the plugin into two libraries - a thin library that just calls
            // _service->Root to launch WPEProcess, and a larger library that is only ever run inside WPEProcess only (we do this for Cobalt and WebKitBrowser)
            _networkManager = service->Root<Exchange::INetworkManager>(_connectionId, 25000, _T("NetworkManagerImplementation"));
            SYSLOG(Logging::Startup, (_T("[NWMGR] NetworkManager instance created, time %lld ms"), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tEntry).count())));
            // Still running inside the main WPEFramework process - the child process will have now been spawned and registered if necessary
            if (_networkManager != nullptr)
            {
                // Register Notifications
                SYSLOG(Logging::Startup, (_T("Registering Notification to NetworkManager")));
                _networkManager->Register(&_notification);

                SYSLOG(Logging::Startup, (_T("Configuring NetworkManager")));
                if (_networkManager->Configure(service->ConfigLine()) != Core::ERROR_NONE)
                {
                    SYSLOG(Logging::Shutdown, (_T("NetworkManager failed to configure")));
                }
                else
                {
#ifdef USE_CONNECTIVITYCHECKMGR
                    RFC_ParamData_t rfcParam = {0};
                    const WDMP_STATUS rfcRetCode = getRFCParameter(
                            const_cast<char*>("NetworkManager"),
                            const_cast<char*>("Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ConnectivityCheckMgr.Enable"),
                            &rfcParam);
                    if (rfcRetCode == WDMP_SUCCESS || rfcRetCode == WDMP_ERR_DEFAULT_VALUE) {
                        m_useConnectivityCheckMgr = (strcasecmp(rfcParam.value, "true") == 0);
                    }
#endif
                    SYSLOG(Logging::Startup, (_T("[NWMGR] Configuring successful, time %lld ms"), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tEntry).count())));
                }

                // Set the plugin log level
                Exchange::INetworkManager::Logging _loglevel;
                _networkManager->GetLogLevel(_loglevel);
                NetworkManagerLogger::SetLevel(static_cast <NetworkManagerLogger::LogLevel>(_loglevel));

                // Register all custom JSON-RPC methods
                SYSLOG(Logging::Startup, (_T("Registering JSONRPC Methods")));
                // Before the methods are registered: the Ping/Trace handlers use it.
                _deferredReplies = std::make_shared<DeferredReply::Registry>(*this);
                RegisterAllMethods();


                // Get IPlugin interface for this plugin
                SYSLOG(Logging::Startup, (_T("Retrieve ComRPC Interface for NetworkManager")));
                _networkManagerImpl = _networkManager->QueryInterface<PluginHost::IPlugin>();
            }
            else
            {
                // Something went wrong, clean up
                SYSLOG(Logging::Shutdown, (_T("NetworkManager out-of-process creation failed")));
                TRACE(Trace::Error, (_T("Failed to initialize NetworkManager")));
                _service->Unregister(&_notification);
                _service = nullptr;

                // Returning a string signals that we failed to initialize - WPEFramework will print this as an error message
                message = _T("Failed to initialize NetworkManager");
            }

            SYSLOG(Logging::Startup, (_T("[NWMGR] NetworkManager initialization time %lld ms"), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tEntry).count())));
            // Success
            return message;
        }

        /**
         * Clean up the plugin when we're deactivated. Should release any resources we were holding
         *
         * Note again this code runs inside the main WPEFramework daemon even if the plugin is set to run out-of-process
         */
        void NetworkManager::Deinitialize(PluginHost::IShell *service)
        {
            ASSERT(_service == service);
            ASSERT(_networkManager != nullptr);

            SYSLOG(Logging::Shutdown, (_T("Deinitializing NetworkManager")));
            if (_networkManager != nullptr)
            {
                // Answer pending deferred callers before the JSON-RPC dispatcher is deactivated. Results that
                // arrive later (the implementation is destroyed further down) are then dropped.
                if (_deferredReplies)
                {
                    const size_t answered = _deferredReplies->Close(Core::ERROR_UNAVAILABLE);
                    if (answered > 0)
                        NMLOG_INFO("Answered %zu pending request(s) with ERROR_UNAVAILABLE", answered);
                }

                SYSLOG(Logging::Shutdown, (_T("Unregister Thunder Notifications for NetworkManager")));
                _service->Unregister(&_notification);

                SYSLOG(Logging::Shutdown, (_T("Unregister Event Notifications of NetworkManager")));
                _networkManager->Unregister(&_notification);

                // Unregister all our JSON-RPC methods
                SYSLOG(Logging::Shutdown, (_T("Unregister JSON RPC Methods of NetworkManager")));
                UnregisterAllMethods();

                // Release the IPlugin
                if(_networkManagerImpl)
                {
                    SYSLOG(Logging::Shutdown, (_T("Release of IPlugin of NetworkManager")));
                    _networkManagerImpl->Release();
                    _networkManagerImpl = nullptr;
                }

                RPC::IRemoteConnection* connection = service->RemoteConnection(_connectionId);

                SYSLOG(Logging::Shutdown, (_T("Release of COMRPC Interface of NetworkManager")));
                _networkManager->Release();
                if (connection != nullptr)
                {
                    SYSLOG(Logging::Shutdown, (_T("Release of Thunder COMRPC Connection of NetworkManager")));
                    // Lets trigger the cleanup sequence for
                    // out-of-process code. Which will guard
                    // that unwilling processes, get shot if
                    // not stopped friendly :-)
                    connection->Terminate();
                    connection->Release();
                }
            }

            // Set everything back to default
            _connectionId = 0;
            _service = nullptr;
            _networkManagerImpl = nullptr;
            _networkManager = nullptr;
            _deferredReplies.reset();
        }

        string NetworkManager::Information() const
        {
            // No additional info to report
            return string();
        }


        void NetworkManager::Deactivated(RPC::IRemoteConnection *connection)
        {
            // Gracefully handle an unexpected termination from the other side of the connection (for example if the remote process crashed)
            // and deactivate ourselves as we cannot continue safely
            if (connection->Id() == _connectionId)
            {
                ASSERT(_service != nullptr);
                // The implementation is gone, so pending Ping/Trace results will never come. COM-RPC normally
                // released its callbacks already (which answers them); this catches anything left.
                if (_deferredReplies)
                {
                    const size_t answered = _deferredReplies->Drain(Core::ERROR_UNAVAILABLE);
                    if (answered > 0)
                        NMLOG_INFO("Answered %zu pending request(s) with ERROR_UNAVAILABLE", answered);
                }
                Core::IWorkerPool::Instance().Submit(PluginHost::IShell::Job::Create(_service, PluginHost::IShell::DEACTIVATED, PluginHost::IShell::FAILURE));
            }
        }
    }
}
