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

#pragma once

// Ping/Trace diagnostics of the NetworkManager implementation (runs in its out-of-process WPEProcess).
//
//   COM-RPC dispatch thread ─ Engine::Submit(kind, job) ─► lane FIFO (≤ MaxQueued) ─► lane worker
//                                   (returns at once)                                  │ ProcessRunner::Run:
//                                                                                      │ ping/traceroute, no shell,
//                                                                                      ▼ hard deadline
//                                   job.onDone(result) ◄─ notifier thread ◄─ finished results (DISPATCHED)
//                                                       or the lane worker itself (INLINE)
//
// One Ping lane and one Trace lane: at most one ping and one traceroute child run at a time, and a Ping never
// waits behind a Trace. The dispatch thread only validates and queues, so other INetworkManager calls are never
// held up by a diagnostic.

#include "Module.h"
#include "INetworkManager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace WPEFramework
{
    namespace Plugin
    {
        namespace Diagnostics
        {
            // What one child process did.
            struct ProcessResult
            {
                bool started = false;   // false: pipe/fork failed, nothing ran
                bool timedOut = false;  // killed at its deadline
                int status = -1;        // waitpid() status
                std::string output;     // stdout and stderr, merged

                bool Succeeded() const;
            };

            // Test seam: unit tests replace the real child processes with canned results.
            class IProcessRunner
            {
            public:
                virtual ~IProcessRunner() = default;
                // Runs argv (no shell) until it exits, the deadline passes or cancel is set; then kills its process group.
                virtual ProcessResult Run(const std::vector<std::string>& argv, const std::chrono::milliseconds deadline, const std::atomic<bool>& cancel) = 0;
            };

            class ProcessRunner : public IProcessRunner
            {
            public:
                ProcessResult Run(const std::vector<std::string>& argv, const std::chrono::milliseconds deadline, const std::atomic<bool>& cancel) override;
            };

            // IP address (optionally IPv6 with %zone) or DNS hostname; never anything a program could take as an
            // option or a shell could interpret.
            bool IsValidEndpoint(const std::string& endpoint);

            // Argument vectors (no shell) and deadlines derived from the request, capped at 120 s.

            std::vector<std::string> PingArgs(const bool ipv6, const uint32_t count, const uint16_t timeout, const std::string& endpoint);
            std::vector<std::string> TraceArgs(const bool ipv6, const uint32_t nqueries, const std::string& endpoint);
            std::chrono::milliseconds PingDeadline(const uint32_t count, const uint16_t timeout);
            std::chrono::milliseconds TraceDeadline(const uint32_t nqueries);

            // Parses ping's summary. The INetworkManager::Ping/Trace "response" JSON is built in
            // NetworkManagerDiagnosticsJson.h.
            Exchange::INetworkManager::PingResult ParsePing(const ProcessResult& result);

            // One worker and one bounded FIFO per kind: at most one Ping and one Trace child run at a time.
            class Engine
            {
            public:
                enum class Kind : uint8_t { PING = 0, TRACE = 1 };

                // Where a job's onDone/onDrop run.
                enum class Notify : uint8_t {
                    // On the notifier thread, so a slow or re-entrant callback (a COM-RPC call to another
                    // process) holds up neither the lane nor a synchronous request queued on it. Results are
                    // delivered one at a time: the callback must not wait for another DISPATCHED result
                    // (see the contract on INetworkManager::IPingCallback).
                    DISPATCHED = 0,
                    // On the lane worker. Only for callbacks that just wake a waiter and never block.
                    INLINE = 1
                };

                struct Job
                {
                    std::vector<std::string> argv;
                    std::string tag;   // names the request in the log (its guid)
                    std::chrono::milliseconds deadline{0};
                    Notify notify = Notify::DISPATCHED;
                    std::function<void(const ProcessResult&)> onDone;
                    std::function<void()> onDrop;   // engine stopped before onDone ran
                };

                // Per kind, jobs waiting to run plus results waiting on the notifier thread.
                static constexpr size_t MaxQueued = 4;

                explicit Engine(std::shared_ptr<IProcessRunner> runner);
                ~Engine();

                Engine(const Engine&) = delete;
                Engine& operator=(const Engine&) = delete;

                // ERROR_NONE, ERROR_INPROGRESS (queue full) or ERROR_UNAVAILABLE (stopped).
                uint32_t Submit(const Kind kind, Job&& job);
                // Kills running children and calls onDrop for every job whose onDone has not run.
                // Waits for an onDone that is already running on the notifier thread.
                void Stop();

            private:
                struct Lane
                {
                    std::mutex lock;
                    std::condition_variable signal;
                    std::deque<Job> queue;
                    size_t undelivered = 0;   // finished DISPATCHED jobs whose onDone has not returned yet
                    std::thread worker;
                };

                struct Finished
                {
                    Lane* lane;
                    Job job;
                    ProcessResult result;
                };

                void Work(Lane& lane);
                void Deliver();   // notifier thread

                std::shared_ptr<IProcessRunner> _runner;
                std::atomic<bool> _stop;
                Lane _lanes[2];

                std::mutex _finishedLock;
                std::condition_variable _finishedSignal;
                std::deque<Finished> _finished;
                std::thread _notifier;
            };
        }
    }
}
