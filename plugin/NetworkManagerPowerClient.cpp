/**
* If not stated otherwise in this file or this component's LICENSE
* file the following copyright and licenses apply:
*
* Copyright 2026 RDK Management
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

#include "NetworkManagerPowerClient.h"
#include "NetworkManagerLogger.h"
#include <com/com.h>
#include <cstdlib>

using namespace WPEFramework;
using namespace WPEFramework::Exchange;
using namespace WPEFramework::Plugin;

// ---------------------------------------------------------------------------
// NetworkManagerPowerClient
// ---------------------------------------------------------------------------

NetworkManagerPowerClient::NetworkManagerPowerClient(INetworkPowerCallback& callback)
    : mCallback(callback)
    , mPreChangeNotification(*this)
    , mChangedNotification(*this)
{
    NMLOG_INFO("NetworkManagerPowerClient ctor");
    if (auto r = Open(RPC::CommunicationTimeOut, Connector(), "org.rdk.PowerManager"); r == Core::ERROR_NONE) {
        // Connected; Operational() will be called by the framework when the proxy is ready
    } else {
        NMLOG_ERROR("failed to open link to PowerManager (error %u)", r);
    }
    NMLOG_INFO("NetworkManagerPowerClient ctor ends");
}

NetworkManagerPowerClient::~NetworkManagerPowerClient()
{
    NMLOG_INFO("shutting down");
    // Stop the power-event thread first so any in-flight work completes
    // before we release the COM-RPC proxy.
    mStopThread = true;
    mQueueCv.notify_one();
    if (mPowerThread.joinable()) {
        mPowerThread.join();
    }
    stopNetworkDebugCapture();
    unregisterEvents();
    Close(Core::infinite);
}

bool NetworkManagerPowerClient::IsValid() const
{
    LOG_ENTRY_FUNCTION();

    return mPowerManager != nullptr;
}

bool NetworkManagerPowerClient::getNetworkStandbyMode() const
{
    LOG_ENTRY_FUNCTION();

    bool standbyMode = false;
    if (IsValid()) {
        if (auto r = mPowerManager->GetNetworkStandbyMode(standbyMode); r != Core::ERROR_NONE) {
            NMLOG_ERROR("GetNetworkStandbyMode failed (%u)", r);
        }
    }
    return standbyMode;
}

void NetworkManagerPowerClient::sendPowerModePreChangeComplete(int transactionId)
{
    LOG_ENTRY_FUNCTION();

    if (IsValid()) {
        if (mClientId == 0) {
            NMLOG_ERROR("sendPowerModePreChangeComplete called with invalid clientId=0, skipping");
            return;
        }
        NMLOG_DEBUG("sending PowerModePreChangeComplete for transactionId=%d, mClientId=%u", transactionId, mClientId);
        mPowerManager->PowerModePreChangeComplete(mClientId, transactionId);
    }
}

void NetworkManagerPowerClient::sendDelayPowerModeChange(int transactionId, int seconds)
{
    LOG_ENTRY_FUNCTION();

    if (IsValid()) {
        if (mClientId == 0) {
            NMLOG_ERROR("sendDelayPowerModeChange called with invalid clientId=0, skipping");
            return;
        }
        if (auto r = mPowerManager->DelayPowerModeChangeBy(mClientId, transactionId, seconds); r != Core::ERROR_NONE) {
            NMLOG_ERROR("DelayPowerModeChangeBy failed (%u)", r);
        }
    }
}

void NetworkManagerPowerClient::Operational(bool upAndRunning)
{
    NMLOG_DEBUG("Operational(%s)", upAndRunning ? "true" : "false");
    if (upAndRunning) {
        if (!IsValid()) {
            mPowerManager = Interface();
            registerEvents();
            // Start the dedicated power-event thread after registration so it
            // is ready to handle events as soon as they can arrive.
            mStopThread = false;
            mPowerThread = std::thread(&NetworkManagerPowerClient::powerThreadLoop, this);
        }
    } else {
        // Stop the power-event thread before unregistering so any in-flight
        // event that was already enqueued is drained.
        mStopThread = true;
        mQueueCv.notify_one();
        if (mPowerThread.joinable()) {
            mPowerThread.join();
        }
        stopNetworkDebugCapture();
        unregisterEvents();
    }
}

void NetworkManagerPowerClient::registerEvents()
{
    NMLOG_DEBUG("registering events");
    if (!IsValid()) {
        NMLOG_ERROR("not in valid state, skipping event registration");
        return;
    }
    if (auto r = mPowerManager->AddPowerModePreChangeClient("org.rdk.NetworkManager", mClientId); r != Core::ERROR_NONE) {
        NMLOG_ERROR("AddPowerModePreChangeClient failed (%u) — skipping pre-change sink", r);
        // mClientId stays 0; do NOT register mPreChangeNotification
    } else {
        NMLOG_INFO("registered as pre-change client, mClientId=%u", mClientId);
        if (auto r2 = mPowerManager->Register(&mPreChangeNotification); r2 != Core::ERROR_NONE) {
            NMLOG_ERROR("register(preChange) failed (%u)", r2);
        }
    }
    if (auto r = mPowerManager->Register(&mChangedNotification); r != Core::ERROR_NONE) {
        NMLOG_ERROR("register(changed) failed (%u)", r);
    }
}

void NetworkManagerPowerClient::unregisterEvents()
{
    NMLOG_DEBUG("unregistering events");
    if (!IsValid()) {
        NMLOG_ERROR("not in valid state, skipping event unregistration");
        return;
    }
    // NOTE: RemovePowerModePreChangeClient MUST be called before Unregister
    if (mClientId != 0) {
        if (auto r = mPowerManager->RemovePowerModePreChangeClient(mClientId); r != Core::ERROR_NONE) {
            NMLOG_ERROR("removePowerModePreChangeClient failed (%u)", r);
        }
        if (auto r = mPowerManager->Unregister(&mPreChangeNotification); r != Core::ERROR_NONE) {
            NMLOG_ERROR("unregister(preChange) failed (%u)", r);
        }
        mClientId = 0;
    }
    if (auto r = mPowerManager->Unregister(&mChangedNotification); r != Core::ERROR_NONE) {
        NMLOG_ERROR("unregister(changed) failed (%u)", r);
    }

    mPowerManager->Release();
    mPowerManager = nullptr;
}

void NetworkManagerPowerClient::startNetworkDebugCapture()
{
    stopNetworkDebugCapture(false);

    NMLOG_INFO("starting NetworkDebug.service");
    if (std::system("systemctl restart --no-block NetworkDebug.service") != 0) {
        NMLOG_ERROR("failed to start NetworkDebug.service");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mNetworkDebugTimerMutex);
        mStopNetworkDebugTimer = false;
    }

    mNetworkDebugTimerThread = std::thread([this]() {
        std::unique_lock<std::mutex> lock(mNetworkDebugTimerMutex);
        const auto deadline = std::chrono::steady_clock::now() + NetworkDebugCaptureTimeout;
        const bool cancelled = mNetworkDebugTimerCv.wait_until(
            lock, deadline, [this] { return mStopNetworkDebugTimer; });

        if (cancelled) {
            return;
        }

        lock.unlock();
        NMLOG_INFO("stopping NetworkDebug.service after capture timeout");
        if (std::system("systemctl stop NetworkDebug.service") != 0) {
            NMLOG_ERROR("failed to stop NetworkDebug.service");
        }
    });
}

void NetworkManagerPowerClient::stopNetworkDebugCapture(bool stopService)
{
    const bool hadActiveCapture = mNetworkDebugTimerThread.joinable();

    {
        std::lock_guard<std::mutex> lock(mNetworkDebugTimerMutex);
        mStopNetworkDebugTimer = true;
    }
    mNetworkDebugTimerCv.notify_all();

    if (mNetworkDebugTimerThread.joinable()) {
        mNetworkDebugTimerThread.join();
    }

    if (stopService && hadActiveCapture) {
        NMLOG_INFO("stopping NetworkDebug.service during plugin shutdown");
        if (std::system("systemctl stop NetworkDebug.service") != 0) {
            NMLOG_ERROR("failed to stop NetworkDebug.service");
        }
    }
}

// ---------------------------------------------------------------------------
// Power event thread
// ---------------------------------------------------------------------------

void NetworkManagerPowerClient::powerThreadLoop()
{
    NMLOG_DEBUG("power event thread started");
    while (true) {
        PowerEvent event{};
        {
            std::unique_lock<std::mutex> lock(mQueueMutex);
            mQueueCv.wait(lock, [this]{ return !mEventQueue.empty() || mStopThread.load(); });

            if (mStopThread) {
                // Drain remaining events with fast acks before exiting so
                // PowerManager is never left waiting on a stale transaction.
                // CHANGED events have no ack protocol — skip them.
                std::vector<PowerEvent> pending;
                while (!mEventQueue.empty()) {
                    pending.push_back(mEventQueue.front());
                    mEventQueue.pop();
                }
                lock.unlock();
                for (const auto& e : pending) {
                    if (e.type == PowerEvent::EventType::PRE_CHANGE) {
                        sendPowerModePreChangeComplete(e.transactionId);
                    }
                }
                break;
            }

            event = mEventQueue.front();
            mEventQueue.pop();
        }
        // Lock released — process event on this thread (blocking is fine here)

        const bool toDeepSleep   = (event.newState     == PowerState::POWER_STATE_STANDBY_DEEP_SLEEP);
        const bool fromDeepSleep = (event.currentState == PowerState::POWER_STATE_STANDBY_DEEP_SLEEP);

        if (event.type == PowerEvent::EventType::CHANGED) {
            // Wakeup notification — no ack required.
            if (fromDeepSleep && event.standbyMode) {
                NMLOG_INFO("power thread — wakeup from DeepSleep standby ON");
                mCallback.OnPowerModeChanged(event.currentState, event.newState);
            } else {
                NMLOG_DEBUG("power thread — CHANGED event, no action (fromDeepSleep=%d networkStandbyMode=%d)",
                           fromDeepSleep, event.standbyMode);
            }
            continue;
        }

        // PRE_CHANGE event processing below
        if (toDeepSleep) {
            startNetworkDebugCapture();
        }

        auto sendAck = [transactionId = event.transactionId, this]() {
            sendPowerModePreChangeComplete(transactionId);
        };

        if ((toDeepSleep || fromDeepSleep) && !event.standbyMode) {
            // Deep-sleep transition with Network Standby OFF: delegate to
            // NetworkManagerImplementation (WiFiDisconnect / reconnect) which
            // will call sendAck() when done.
            NMLOG_INFO("power thread — %s DeepSleep standby OFF",
                       toDeepSleep ? "to" : "from");
            mCallback.OnPowerModePreChange(event.currentState, event.newState, sendAck);
        } else {
            // standby ON or non-DeepSleep: no WiFi action needed, ack immediately.
            NMLOG_DEBUG("power thread ack (standbyMode=%d toDeepSleep=%d fromDeepSleep=%d)",
                       event.standbyMode, toDeepSleep, fromDeepSleep);
            sendAck();
        }
    }
    NMLOG_INFO("power event thread stopped");
}

// ---------------------------------------------------------------------------
// PreChangeNotification
// ---------------------------------------------------------------------------

void NetworkManagerPowerClient::PreChangeNotification::OnPowerModePreChange(
    const PowerState currentState, const PowerState newState,
    const int transactionId, const int stateChangeAfter)
{
    NMLOG_DEBUG("OnPowerModePreChange current=%d new=%d txId=%d after=%ds",
               static_cast<int>(currentState), static_cast<int>(newState), transactionId, stateChangeAfter);

    // Query standby mode
    const bool standbyMode = mClient.getNetworkStandbyMode();

    // Cache for use by ChangedNotification
    mClient.mLastChangeStandbyMode = standbyMode;

    // Reserve a delay window now (before returning) so PowerManager knows to
    // wait at least 5 s.
    if (newState == PowerState::POWER_STATE_STANDBY_DEEP_SLEEP && !standbyMode) {
        mClient.sendDelayPowerModeChange(transactionId, 5);
    }

    // Enqueue and return immediately so the COM-RPC dispatcher thread is freed.
    {
        std::lock_guard<std::mutex> lock(mClient.mQueueMutex);
        mClient.mEventQueue.push(PowerEvent{PowerEvent::EventType::PRE_CHANGE,
                                            currentState, newState, standbyMode, transactionId});
    }
    mClient.mQueueCv.notify_one();
}

// ---------------------------------------------------------------------------
// ChangedNotification
// ---------------------------------------------------------------------------

void NetworkManagerPowerClient::ChangedNotification::OnPowerModeChanged(
    const PowerState currentState, const PowerState newState)
{
    NMLOG_DEBUG("OnPowerModeChanged current=%d new=%d",
               static_cast<int>(currentState), static_cast<int>(newState));

    // Use the cached standby mode
    const bool standbyMode = mClient.mLastChangeStandbyMode;

    // Enqueue and return immediately so the COM-RPC dispatcher thread is freed.
    {
        std::lock_guard<std::mutex> lock(mClient.mQueueMutex);
        mClient.mEventQueue.push(PowerEvent{PowerEvent::EventType::CHANGED,
                                            currentState, newState, standbyMode, 0});
    }
    mClient.mQueueCv.notify_one();
}
