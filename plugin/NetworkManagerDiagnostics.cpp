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

#include "NetworkManagerDiagnostics.h"
#include "NetworkManagerLogger.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sstream>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std;

namespace WPEFramework
{
    namespace Plugin
    {
        namespace Diagnostics
        {
            namespace
            {
                constexpr size_t MaxOutputBytes = 1024 * 1024;
                constexpr int PollSliceMs = 100;
                constexpr int64_t DeadlineMarginMs = 5000;
                constexpr int64_t DeadlineCapMs = 120000;
                // Must match ping's "-i 0.002" in PingArgs().
                constexpr int64_t PingIntervalMs = 2;
                // traceroute -w 3 -m 6: at most 3 s per probe, 6 hops
                constexpr int64_t TraceMsPerQuery = 3000 * 6;

                bool IsHostnameChar(const char c)
                {
                    return ((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9')) || (c == '-');
                }

                bool IsValidHostname(const string& name)
                {
                    size_t labelLength = 0;
                    char previous = '.';
                    for (const char c : name)
                    {
                        if (c == '.')
                        {
                            if ((labelLength == 0) || (previous == '-'))
                                return false;
                            labelLength = 0;
                        }
                        else if (IsHostnameChar(c))
                        {
                            if ((c == '-') && (labelLength == 0))
                                return false;
                            if (++labelLength > 63)
                                return false;
                        }
                        else
                        {
                            return false;
                        }
                        previous = c;
                    }
                    // A single trailing dot (absolute name) leaves labelLength at 0 but is valid.
                    return !name.empty() && (previous != '-');
                }

                bool IsValidIPv6WithZone(const string& endpoint)
                {
                    const size_t percent = endpoint.find('%');
                    if ((percent == string::npos) || (percent + 1 >= endpoint.size()) || (endpoint.size() - percent - 1 >= IF_NAMESIZE))
                        return false;

                    struct in6_addr address;
                    if (inet_pton(AF_INET6, endpoint.substr(0, percent).c_str(), &address) != 1)
                        return false;

                    for (size_t i = percent + 1; i < endpoint.size(); ++i)
                    {
                        const char c = endpoint[i];
                        if (!IsHostnameChar(c) && (c != '_') && (c != '.'))
                            return false;
                    }
                    return true;
                }

                std::chrono::milliseconds Capped(const int64_t ms)
                {
                    return std::chrono::milliseconds(std::min(ms, DeadlineCapMs));
                }

                void CloseInheritedFds()
                {
#ifdef SYS_close_range
                    if (::syscall(SYS_close_range, STDERR_FILENO + 1, ~0U, 0) == 0)
                        return;
#endif
                    long maxFd = ::sysconf(_SC_OPEN_MAX);
                    if ((maxFd < 0) || (maxFd > 65536))
                        maxFd = 65536;
                    for (long fd = STDERR_FILENO + 1; fd < maxFd; ++fd)
                        ::close(static_cast<int>(fd));
                }
            }

            bool ProcessResult::Succeeded() const
            {
                return started && !timedOut && WIFEXITED(status) && (WEXITSTATUS(status) == 0);
            }

            ProcessResult ProcessRunner::Run(const std::vector<string>& argv, const std::chrono::milliseconds deadline, const std::atomic<bool>& cancel)
            {
                ProcessResult result;
                if (argv.empty())
                    return result;

                // Built before fork(): the child must not allocate.
                std::vector<char*> args;
                for (const string& arg : argv)
                    args.push_back(const_cast<char*>(arg.c_str()));
                args.push_back(nullptr);
                // Reported in the output if execvp() fails, as the shell did when commands ran through popen().
                const string notFound = argv[0] + ": not found\n";
                const string cannotExecute = argv[0] + ": cannot execute\n";

                int fds[2];
                if (::pipe2(fds, O_CLOEXEC) != 0)
                {
                    NMLOG_ERROR("pipe2 failed: %s", strerror(errno));
                    return result;
                }

                const pid_t pid = ::fork();
                if (pid < 0)
                {
                    NMLOG_ERROR("fork failed: %s", strerror(errno));
                    ::close(fds[0]);
                    ::close(fds[1]);
                    return result;
                }

                if (pid == 0)
                {
                    // Child: async-signal-safe calls only.
                    ::setpgid(0, 0);
                    ::dup2(fds[1], STDOUT_FILENO);
                    ::dup2(fds[1], STDERR_FILENO);
                    CloseInheritedFds();
                    ::execvp(args[0], args.data());
                    const string& failure = (errno == ENOENT) ? notFound : cannotExecute;
                    while ((::write(STDERR_FILENO, failure.data(), failure.size()) < 0) && (errno == EINTR))
                    {
                    }
                    ::_exit(127);
                }

                // Also set from the parent so kill(-pid) works even if the child has not run yet.
                ::setpgid(pid, pid);
                ::close(fds[1]);
                result.started = true;
                NMLOG_DEBUG("Started %s as pid %d in its own process group; deadline %lld ms", argv[0].c_str(), pid,
                            static_cast<long long>(deadline.count()));

                const auto end = std::chrono::steady_clock::now() + deadline;
                int readFd = fds[0];
                bool exited = false;
                int status = -1;
                char buffer[4096];

                // Runs until the child is reaped AND its output is closed: a descendant may still hold the pipe.
                while (!exited || (readFd >= 0))
                {
                    if (cancel.load())
                        break;
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= end)
                    {
                        result.timedOut = true;
                        break;
                    }
                    const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(end - now).count());
                    const int slice = std::max(1, std::min(remaining, PollSliceMs));

                    if (readFd >= 0)
                    {
                        struct pollfd entry = { readFd, POLLIN, 0 };
                        const int ready = ::poll(&entry, 1, slice);
                        if (ready > 0)
                        {
                            const ssize_t length = ::read(readFd, buffer, sizeof(buffer));
                            if (length > 0)
                            {
                                // Keep reading past the cap so the child never blocks on a full pipe.
                                const size_t room = MaxOutputBytes - std::min(MaxOutputBytes, result.output.size());
                                if ((room > 0) && (static_cast<size_t>(length) > room))
                                    NMLOG_DEBUG("Output of %s (pid %d) exceeds %zu bytes; the rest is discarded",
                                                argv[0].c_str(), pid, MaxOutputBytes);
                                result.output.append(buffer, std::min(static_cast<size_t>(length), room));
                                continue;
                            }
                            if ((length < 0) && (errno == EINTR))
                                continue;
                            ::close(readFd);
                            readFd = -1;
                        }
                        else if ((ready < 0) && (errno != EINTR))
                        {
                            ::close(readFd);
                            readFd = -1;
                        }
                    }
                    else
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(slice, 10)));
                    }

                    if (!exited)
                    {
                        const pid_t reaped = ::waitpid(pid, &status, WNOHANG);
                        if ((reaped == pid) || ((reaped < 0) && (errno != EINTR)))
                            exited = true;
                    }
                }

                if (!exited || (readFd >= 0))
                {
                    NMLOG_DEBUG("Killing process group %d of %s: %s", pid, argv[0].c_str(),
                                (result.timedOut ? "deadline passed" : (cancel.load() ? "engine stopping"
                                                                                       : "output still open")));
                    // The group outlives a reaped leader while any member is left, so this still reaches descendants.
                    ::kill(-pid, SIGKILL);
                    if (!exited)
                    {
                        ::kill(pid, SIGKILL);
                        while ((::waitpid(pid, &status, 0) < 0) && (errno == EINTR))
                        {
                        }
                    }
                }
                if (readFd >= 0)
                    ::close(readFd);

                result.status = status;
                NMLOG_DEBUG("%s (pid %d) ended: %s %d, %zu bytes of output", argv[0].c_str(), pid,
                            (WIFEXITED(status) ? "exit status" : "signal"),
                            (WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? WTERMSIG(status) : -1)),
                            result.output.size());
                return result;
            }

            bool IsValidEndpoint(const string& endpoint)
            {
                // An embedded NUL would let inet_pton() and execvp() see only the part before it.
                if (endpoint.empty() || (endpoint[0] == '-') || (endpoint.find('\0') != string::npos))
                    return false;
                const size_t maxLength = (endpoint.back() == '.') ? 254 : 253;
                if (endpoint.size() > maxLength)
                    return false;

                struct in_addr v4;
                struct in6_addr v6;
                if ((inet_pton(AF_INET, endpoint.c_str(), &v4) == 1) || (inet_pton(AF_INET6, endpoint.c_str(), &v6) == 1))
                    return true;

                if (endpoint.find('%') != string::npos)
                    return IsValidIPv6WithZone(endpoint);

                return IsValidHostname(endpoint);
            }

            // "--" ends option parsing (busybox 1.35 ping/traceroute honour it); IsValidEndpoint() already rejects a leading '-'.
            // -q: only the summary is parsed, and per-packet lines could push it past MaxOutputBytes.
            std::vector<string> PingArgs(const bool ipv6, const uint32_t count, const uint16_t timeout, const string& endpoint)
            {
                return { (ipv6 ? "ping6" : "ping"), "-q", "-c", std::to_string(count), "-W", std::to_string(timeout),
                         "-i", "0.002", "--", endpoint };
            }

            std::vector<string> TraceArgs(const bool ipv6, const uint32_t nqueries, const string& endpoint)
            {
                return { (ipv6 ? "traceroute6" : "traceroute"), "-w", "3", "-m", "6", "-q", std::to_string(nqueries), "--", endpoint, (ipv6 ? "64" : "52") };
            }

            std::chrono::milliseconds PingDeadline(const uint32_t count, const uint16_t timeout)
            {
                // Each probe takes the pacing interval and, at worst, the reply timeout.
                return Capped(static_cast<int64_t>(count) * (timeout * 1000 + PingIntervalMs) + DeadlineMarginMs);
            }

            std::chrono::milliseconds TraceDeadline(const uint32_t nqueries)
            {
                return Capped(static_cast<int64_t>(nqueries) * TraceMsPerQuery + DeadlineMarginMs);
            }

            // Moved unchanged from the old popen() implementation: values keep ping's own text (e.g. packetLoss " 0",
            // tripMax "20.197 ms" from busybox), because JSON-RPC callers have always received them that way.
            Exchange::INetworkManager::PingResult ParsePing(const ProcessResult& result)
            {
                Exchange::INetworkManager::PingResult ping{};
                std::istringstream output(result.output);
                string line;
                while (std::getline(output, line))
                {
                    if( line.find( "packet" ) != string::npos )
                    {
                        //Example: 10 packets transmitted, 10 packets received, 0% packet loss
                        ping.countsReported = true;
                        stringstream ss( line );
                        int transCount;
                        ss >> transCount;
                        ping.packetsTransmitted = transCount;

                        string token;
                        getline( ss, token, ',' );
                        getline( ss, token, ',' );
                        stringstream ss2( token );
                        int rxCount;
                        ss2 >> rxCount;
                        ping.packetsReceived = rxCount;

                        getline( ss, token, ',' );
                        ping.packetLoss = token.substr(0, token.find("%"));

                    }
                    else if( line.find( "min/avg/max" ) != string::npos )
                    {
                        //Example: round-trip min/avg/max = 17.038/18.310/20.197 ms
                        stringstream ss( line );
                        string fullpath;
                        getline( ss, fullpath, '=' );
                        getline( ss, fullpath, '=' );

                        int index = fullpath.find("/");
                        if (index >= 0)
                        {
                            ping.tripMin = fullpath.substr(0, fullpath.find("/"));
                        }

                        index = fullpath.find("/");
                        if (index >= 0)
                        {
                            fullpath = fullpath.substr(index + 1, fullpath.length());
                            ping.tripAvg = fullpath.substr(0, fullpath.find("/"));
                        }

                        index = fullpath.find("/");
                        if (index >= 0)
                        {
                            fullpath = fullpath.substr(index + 1, fullpath.length());
                            ping.tripMax = fullpath.substr(0, fullpath.find("/"));
                        }

                        index = fullpath.find("/");
                        if (index >= 0)
                        {
                            fullpath = fullpath.substr(index + 1, fullpath.length());
                            ping.tripStdDev = fullpath;
                        }
                    }
                    else if( line.find( "bad" ) != string::npos )
                    {
                        ping.success = false;
                        ping.error = "Bad Address";
                    }
                }

                if (result.Succeeded()) {
                    ping.success = true;
                } else {
                    ping.success = false;
                    ping.error = "Could not ping endpoint";
                }
                return ping;
            }

            // "ping 'guid'" or "traceroute6 'guid'", to name a job in the log.
            static string Name(const Engine::Job& job)
            {
                return (job.argv.empty() ? string("?") : job.argv[0]) + " '" + job.tag + "'";
            }

            Engine::Engine(std::shared_ptr<IProcessRunner> runner)
                : _runner(std::move(runner))
                , _stop(false)
            {
                for (Lane& lane : _lanes)
                    lane.worker = std::thread(&Engine::Work, this, std::ref(lane));
                _notifier = std::thread(&Engine::Deliver, this);
            }

            Engine::~Engine()
            {
                Stop();
            }

            // Runs on the caller's thread (the implementation's COM-RPC dispatch thread) and never blocks on a
            // child: it only queues the job for the lane worker.
            uint32_t Engine::Submit(const Kind kind, Job&& job)
            {
                Lane& lane = _lanes[static_cast<uint8_t>(kind)];
                std::lock_guard<std::mutex> guard(lane.lock);
                if (_stop.load())
                {
                    NMLOG_DEBUG("%s not queued: engine stopped", Name(job).c_str());
                    return Core::ERROR_UNAVAILABLE;
                }
                // Undelivered results count too: a notifier stuck in a slow callback must not let the lane keep
                // admitting jobs whose results would pile up behind it.
                if ((lane.queue.size() + lane.undelivered) >= MaxQueued)
                {
                    NMLOG_DEBUG("%s not queued: lane full (%zu waiting to run, %zu waiting for delivery)",
                                Name(job).c_str(), lane.queue.size(), lane.undelivered);
                    return Core::ERROR_INPROGRESS;
                }
                NMLOG_DEBUG("%s queued at position %zu (%zu waiting for delivery)", Name(job).c_str(),
                            lane.queue.size() + 1, lane.undelivered);
                lane.queue.push_back(std::move(job));
                lane.signal.notify_one();
                return Core::ERROR_NONE;
            }

            // Every job submitted ends with exactly one of onDone or onDrop. Stop() calls onDrop for each job that
            // has not reached onDone: queued jobs, the running ones (their children are killed) and finished
            // results the notifier has not delivered yet.
            void Engine::Stop()
            {
                _stop.store(true);   // the runner sees it too and kills running children

                std::deque<Job> dropped;
                for (Lane& lane : _lanes)
                {
                    std::lock_guard<std::mutex> guard(lane.lock);
                    for (Job& job : lane.queue)
                        dropped.push_back(std::move(job));
                    lane.queue.clear();
                    lane.signal.notify_all();
                }
                {
                    std::lock_guard<std::mutex> guard(_finishedLock);
                    _finishedSignal.notify_all();
                }

                // Workers return promptly: the runner honours _stop and they never call a dispatched onDone.
                for (Lane& lane : _lanes)
                {
                    if (lane.worker.joinable())
                        lane.worker.join();
                }
                for (Job& job : dropped)
                {
                    NMLOG_DEBUG("%s dropped while queued: engine stopping", Name(job).c_str());
                    if (job.onDrop)
                        job.onDrop();
                }

                // May wait for an onDone that is running (a COM-RPC call is bounded by its timeout).
                if (_notifier.joinable())
                    _notifier.join();
                std::deque<Finished> undelivered;
                {
                    std::lock_guard<std::mutex> guard(_finishedLock);
                    undelivered.swap(_finished);
                }
                for (Finished& finished : undelivered)
                {
                    NMLOG_DEBUG("%s result dropped before delivery: engine stopping", Name(finished.job).c_str());
                    if (finished.job.onDrop)
                        finished.job.onDrop();
                }
            }

            // Lane worker: runs one child at a time, in FIFO order.
            void Engine::Work(Lane& lane)
            {
                while (true)
                {
                    Job job;
                    {
                        std::unique_lock<std::mutex> guard(lane.lock);
                        lane.signal.wait(guard, [&] { return _stop.load() || !lane.queue.empty(); });
                        if (_stop.load())
                            return;
                        job = std::move(lane.queue.front());
                        lane.queue.pop_front();
                    }

                    NMLOG_DEBUG("%s starting", Name(job).c_str());
                    const auto started = std::chrono::steady_clock::now();
                    const ProcessResult result = _runner->Run(job.argv, job.deadline, _stop);
                    NMLOG_DEBUG("%s finished after %lld ms", Name(job).c_str(),
                                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started).count()));
                    if (_stop.load())
                    {
                        NMLOG_DEBUG("%s dropped: engine stopping", Name(job).c_str());
                        if (job.onDrop)
                            job.onDrop();
                        return;
                    }
                    if (result.timedOut)
                        NMLOG_WARNING("%s killed after %lld ms deadline", job.argv[0].c_str(),
                                      static_cast<long long>(job.deadline.count()));

                    if (job.notify == Notify::INLINE)
                    {
                        job.onDone(result);
                        continue;
                    }
                    // Hand the result to the notifier and take the next job at once; until the result has been
                    // delivered it still takes one of the lane's MaxQueued places (see Submit()).
                    {
                        std::lock_guard<std::mutex> guard(lane.lock);
                        ++lane.undelivered;
                    }
                    std::lock_guard<std::mutex> guard(_finishedLock);
                    _finished.push_back(Finished{ &lane, std::move(job), result });
                    _finishedSignal.notify_one();
                }
            }

            // Notifier thread: delivers DISPATCHED results one at a time, in the order they finished.
            void Engine::Deliver()
            {
                while (true)
                {
                    Finished finished;
                    {
                        std::unique_lock<std::mutex> guard(_finishedLock);
                        _finishedSignal.wait(guard, [&] { return _stop.load() || !_finished.empty(); });
                        if (_stop.load())
                            return;
                        finished = std::move(_finished.front());
                        _finished.pop_front();
                    }
                    NMLOG_DEBUG("%s delivering result", Name(finished.job).c_str());
                    const auto started = std::chrono::steady_clock::now();
                    finished.job.onDone(finished.result);
                    NMLOG_DEBUG("%s result delivered in %lld ms", Name(finished.job).c_str(),
                                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started).count()));

                    std::lock_guard<std::mutex> guard(finished.lane->lock);
                    --finished.lane->undelivered;
                }
            }
        }
    }
}
