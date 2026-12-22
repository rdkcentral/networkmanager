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

// Deferred JSON-RPC replies for any Thunder plugin.
//
// A JSON-RPC handler normally answers by returning. A handler whose work takes long (for example a Ping that
// runs in another process) can instead return ReplyLater: Thunder then sends no response, and the plugin sends
// it later with PluginHost::JSONRPC::Response(context, ...), on the caller's channel and with the caller's id.
// The WPEFramework thread that ran the handler is free in the meantime.
//
//   handler ──► Registry::Invoke(context, start, onFailure, result)
//                 ├─ registers the request (an Entry) and creates its PendingReply
//                 ├─ start(PendingReply): hands it to whatever completes the request (e.g. a COM-RPC callback)
//                 └─ returns ReplyLater (connected caller), or waits and returns the result (direct caller)
//   later:     PendingReply::Respond(json) / Fail(error) ──► Registry ──► JSONRPC::Response(context, ...)
//   teardown:  Registry::Close() / Drain() answer every request that is still pending
//
// Every request accepted by Invoke() is answered exactly once: whichever of completion, failure, release of the
// PendingReply or Close()/Drain() reaches the Entry first (under Registry::_lock) sends the answer and removes
// the Entry; the others find it gone and do nothing.
//
// Respond()/Fail() answer at once but return only after start() has returned (see StartGate): a COM-RPC
// callback's Completed() must not return before the call that passed the callback has returned.
//
// This is the only place that depends on Thunder's deferred-reply conventions; porting to another Thunder
// release or to CallbackFunction registration should only need changes here. Depends on nothing but Thunder
// and the including plugin's Module.h.

#include "Module.h"

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

// Debug log hook: the plugin's Module.h may route it to the plugin's logger; otherwise nothing is logged.
#ifndef DEFERRED_REPLY_DEBUG
#define DEFERRED_REPLY_DEBUG(...)
#endif

namespace WPEFramework
{
    namespace Plugin
    {
        namespace DeferredReply
        {
            // Thunder R4 PluginServer.h: a handler returning ~0 gets no response now;
            // JSONRPC::Response(Context, ...) sends it later.
            constexpr uint32_t ReplyLater = static_cast<uint32_t>(~0);
            // Channel id used by in-process IDispatcher::Invoke callers (e.g. UtilsJsonrpcDirectLink);
            // a later reply cannot reach them.
            constexpr uint32_t DirectCallerChannel = static_cast<uint32_t>(~0);
            // Request id Thunder passes when the request has no "id" (a JSON-RPC notification); Thunder sends no
            // response to it, so a deferred reply must not be sent either.
            constexpr uint32_t NoRequestId = static_cast<uint32_t>(~0);

            // Turns a failure code into the handler's return code and its JSON-RPC result (or error text).
            // Method-specific: e.g. NetworkManager.1.Trace answers most failures with {"success":false}.
            using FailureShaper = std::function<uint32_t(const uint32_t error, string& reply)>;

            class Registry;

            // Opens when Registry::Invoke()'s start() returns, i.e. when the COM-RPC call that handed a callback
            // to the implementation (e.g. PingAsync) has returned in this process.
            //
            // Why completions wait for it (RDKEMW-30592): the implementation's reference to the callback is
            // added on this side only when that call returns (Thunder R4 applies the cached AddRef in the
            // proxy, after the reply arrives). The implementation calls Completed() and then Release() on
            // another thread, and Thunder runs each incoming call on any free WPEFramework thread. If
            // Completed() returned while the call's reply was still waiting to be processed, that Release()
            // could arrive first, drop the starter's own reference and destroy the callback; the pending AddRef
            // then touches freed memory and WPEFramework crashes. Holding Completed() until start() has
            // returned makes the Release() follow the AddRef.
            class StartGate
            {
            public:
                StartGate() : _starter(std::this_thread::get_id()) {}
                StartGate(const StartGate&) = delete;
                StartGate& operator=(const StartGate&) = delete;

                void Open()
                {
                    {
                        std::lock_guard<std::mutex> guard(_lock);
                        _open = true;
                    }
                    _opened.notify_all();
                }

                // Returns whether it had to wait. Never waits on the starting thread itself: a completion
                // delivered from inside start() cannot wait for start() to return.
                bool Wait()
                {
                    if (std::this_thread::get_id() == _starter)
                        return false;
                    std::unique_lock<std::mutex> guard(_lock);
                    if (_open)
                        return false;
                    _opened.wait(guard, [this] { return _open; });
                    return true;
                }

            private:
                std::mutex _lock;
                std::condition_variable _opened;
                bool _open = false;
                const std::thread::id _starter;
            };

            // The right and the duty to answer one deferred request. Move-only; answers at most once.
            // Destroying it unanswered abandons the request, which is then answered as failed with
            // ERROR_UNAVAILABLE.
            // It is moved, never copied: from Registry::Invoke() into the starter, then into the object that
            // completes the request (a CallbackReply). Each move leaves the source empty, so only one owner
            // can ever answer.
            class PendingReply
            {
            public:
                PendingReply() = default;
                PendingReply(PendingReply&& other) noexcept
                    : _registry(std::move(other._registry)), _id(other._id), _started(std::move(other._started)) {}
                PendingReply& operator=(PendingReply&& other) noexcept
                {
                    if (this != &other)
                    {
                        Abandon();   // the request this object held so far is given up, not leaked
                        _registry = std::move(other._registry);
                        _id = other._id;
                        _started = std::move(other._started);
                    }
                    return *this;
                }
                PendingReply(const PendingReply&) = delete;
                PendingReply& operator=(const PendingReply&) = delete;
                ~PendingReply() { Abandon(); }

                bool IsPending() const { return (_registry != nullptr); }
                // The plugin that owns the request, or nullptr once answered.
                Core::IUnknown* Plugin() const;

                // Answers with ERROR_NONE and result as the JSON-RPC result.
                // Both answer at once, but return only after the request's start() has returned (see StartGate).
                void Respond(const string& result);
                // Answers through the request's FailureShaper.
                void Fail(const uint32_t error);

            private:
                friend class Registry;
                PendingReply(const std::shared_ptr<Registry>& registry, const uint64_t id,
                             const std::shared_ptr<StartGate>& started)
                    : _registry(registry), _id(id), _started(started) {}
                void Abandon();
                void WaitUntilStarted();

                // Holds the Registry alive: a late completion after the plugin dropped its Registry still finds it.
                std::shared_ptr<Registry> _registry;   // nullptr once answered (or never set)
                uint64_t _id = 0;                      // the Entry in _registry
                std::shared_ptr<StartGate> _started;   // opened when Invoke()'s start() returns
            };

            // Base for a COM-RPC callback object that completes one deferred request: the derived class
            // implements INTERFACE's methods and answers through _reply.
            // The callback holds a reference to its plugin, so the plugin's library (with the callback's code)
            // stays loaded for as long as another process holds the callback, even after the plugin has been
            // deactivated.
            // Create it with Core::Service<Derived>::Create<INTERFACE>(std::move(reply), ...): the result is
            // reference counted, so the implementation can AddRef() it and Release() it from another process.
            template <typename INTERFACE>
            class CallbackReply : public INTERFACE
            {
            public:
                CallbackReply(const CallbackReply&) = delete;
                CallbackReply& operator=(const CallbackReply&) = delete;

                // BEGIN_INTERFACE_MAP cannot be used: AddRef() is not found in a dependent base without this->.
                void* QueryInterface(const uint32_t interfaceNumber) override
                {
                    if (interfaceNumber == INTERFACE::ID)
                    {
                        this->AddRef();
                        return static_cast<void*>(static_cast<INTERFACE*>(this));
                    }
                    if (interfaceNumber == Core::IUnknown::ID)
                    {
                        this->AddRef();
                        return static_cast<void*>(static_cast<Core::IUnknown*>(this));
                    }
                    return nullptr;
                }

            protected:
                explicit CallbackReply(PendingReply&& reply) : _plugin(reply.Plugin()), _reply(std::move(reply))
                {
                    if (_plugin != nullptr)
                        _plugin->AddRef();
                }
                // Runs when the last reference is released: normally after the result was delivered; without a
                // result when the implementation stopped or its process died (COM-RPC releases its references).
                ~CallbackReply() override
                {
                    _reply = PendingReply();   // An unanswered reply is answered while the plugin is still referenced.
                    if (_plugin != nullptr)
                        _plugin->Release();
                }

                Core::IUnknown* const _plugin;
                PendingReply _reply;
            };

            // One per plugin: tracks every deferred request of that plugin until it has been answered.
            // Owned through std::shared_ptr: every PendingReply holds a reference, so the Registry outlives the
            // plugin's own pointer to it for as long as any request object exists.
            class Registry : public std::enable_shared_from_this<Registry>
            {
            public:
                // Hands the reply to whatever completes the request; returns the error code of starting it.
                // Completions are held until it returns, so it must not wait for one (see StartGate).
                using Starter = std::function<uint32_t(PendingReply&& reply)>;

                explicit Registry(PluginHost::JSONRPC& owner) : _owner(&owner), _plugin(owner) {}
                Registry(const Registry&) = delete;
                Registry& operator=(const Registry&) = delete;

                // Returns ReplyLater for connected callers; direct callers wait here and get the result
                // synchronously. A start failure is returned synchronously, shaped by onFailure.
                //
                // "Start window": while start() runs, the request is already registered, so a fast completion,
                // a failure or Close()/Drain() can answer it at once. Only an abandon (the PendingReply destroyed
                // unanswered) is just recorded, because start() may still fail: its own error code must then be
                // returned, not ERROR_UNAVAILABLE.
                uint32_t Invoke(const Core::JSONRPC::Context& context, const Starter& start,
                                const FailureShaper& onFailure, string& reply)
                {
                    // The owner may drop its reference during Close() while a direct caller still waits here.
                    const std::shared_ptr<Registry> keepAlive = shared_from_this();
                    const bool direct = (context.ChannelId() == DirectCallerChannel);
                    uint64_t id;
                    {
                        std::lock_guard<std::mutex> guard(_lock);
                        if (_owner == nullptr)
                        {
                            DEFERRED_REPLY_DEBUG("Registry closed: channel %u id %u answered with ERROR_UNAVAILABLE",
                                                 context.ChannelId(), context.Sequence());
                            return onFailure(Core::ERROR_UNAVAILABLE, reply);
                        }
                        id = ++_lastId;
                        _pending.emplace(std::piecewise_construct, std::forward_as_tuple(id),
                                         std::forward_as_tuple(id, context, onFailure, direct));
                    }
                    DEFERRED_REPLY_DEBUG("Entry %llu registered for channel %u id %u (%s)",
                                         static_cast<unsigned long long>(id), context.ChannelId(), context.Sequence(),
                                         (direct ? "direct caller: waits here for the result"
                                                 : (context.Sequence() == NoRequestId ? "notification: no reply"
                                                                                      : "reply later")));

                    uint32_t rc;
                    const std::shared_ptr<StartGate> started = std::make_shared<StartGate>();
                    {
                        PendingReply pending(keepAlive, id, started);
                        rc = start(std::move(pending));
                    }   // A reply the starter did not keep is abandoned here, inside the start window.
                    started->Open();   // The call that passed the reply on has returned: completions may return.

                    std::unique_lock<std::mutex> guard(_lock);
                    auto it = _pending.find(id);
                    if (it == _pending.end())
                    {
                        // Already answered while start() was running (fast completion, Drain or Close).
                        DEFERRED_REPLY_DEBUG("Entry %llu answered while starting; handler returns ReplyLater",
                                             static_cast<unsigned long long>(id));
                        return ReplyLater;
                    }

                    // A direct caller's entry stays until collected below: if it was already answered while
                    // start() was running, that first answer wins over the start error.
                    if ((rc != Core::ERROR_NONE) && !it->second.done)
                    {
                        _pending.erase(it);
                        guard.unlock();
                        DEFERRED_REPLY_DEBUG("Entry %llu not started (error %u); answered synchronously and removed",
                                             static_cast<unsigned long long>(id), rc);
                        return onFailure(rc, reply);
                    }

                    // Started: from now on an abandon answers at once (with ERROR_UNAVAILABLE).
                    it->second.starting = false;
                    if (it->second.abandoned && !it->second.done && Answer(it->second, Core::ERROR_UNAVAILABLE))
                        _pending.erase(it);

                    if (!direct)
                    {
                        DEFERRED_REPLY_DEBUG("Entry %llu started; handler returns ReplyLater (%zu pending)",
                                             static_cast<unsigned long long>(id), _pending.size());
                        return ReplyLater;
                    }

                    // Direct caller: its reply cannot be sent later, so wait here until Send() stores it.
                    _signal.wait(guard, [this, id] { return _pending.at(id).done; });
                    it = _pending.find(id);
                    reply = it->second.reply;
                    const uint32_t code = it->second.code;
                    _pending.erase(it);
                    DEFERRED_REPLY_DEBUG("Entry %llu: direct caller gets code %u; removed",
                                         static_cast<unsigned long long>(id), code);
                    return code;
                }

                // Answers every pending request as failed with error; returns how many were answered.
                // Used when the implementation is lost but the plugin stays up for now.
                size_t Drain(const uint32_t error)
                {
                    std::lock_guard<std::mutex> guard(_lock);
                    return DrainLocked(error);
                }

                // Drain, then drop every later result: call before the plugin's JSON-RPC dispatcher goes away.
                size_t Close(const uint32_t error)
                {
                    std::lock_guard<std::mutex> guard(_lock);
                    const size_t answered = DrainLocked(error);
                    _owner = nullptr;
                    return answered;
                }

            private:
                friend class PendingReply;

                // One accepted request.
                struct Entry
                {
                    Entry(const uint64_t entryId, const Core::JSONRPC::Context& requestContext,
                          const FailureShaper& failureShaper, const bool directCaller)
                        : id(entryId), context(requestContext), onFailure(failureShaper), direct(directCaller)
                        , notification(!directCaller && (requestContext.Sequence() == NoRequestId)) {}

                    const uint64_t id;
                    const Core::JSONRPC::Context context;   // caller's channel and request id: where the reply goes
                    const FailureShaper onFailure;
                    const bool direct;
                    const bool notification;  // no "id": answered (removed) like any other entry, but never sent
                    bool starting = true;     // Invoke() is still inside start()
                    bool abandoned = false;   // the PendingReply was destroyed unanswered while starting
                    bool done = false;        // direct callers only: answered, waiting to be collected
                    uint32_t code = Core::ERROR_NONE;
                    string reply;
                };

                // Entry points of PendingReply (see the inline definitions at the end of this file).
                void Respond(const uint64_t id, const string& result)
                {
                    std::lock_guard<std::mutex> guard(_lock);
                    auto it = _pending.find(id);
                    if ((it == _pending.end()) || it->second.done)
                        DEFERRED_REPLY_DEBUG("Entry %llu already answered; late result ignored",
                                             static_cast<unsigned long long>(id));
                    else if (Send(it->second, Core::ERROR_NONE, result))
                        _pending.erase(it);
                }

                void Fail(const uint64_t id, const uint32_t error)
                {
                    std::lock_guard<std::mutex> guard(_lock);
                    auto it = _pending.find(id);
                    if ((it == _pending.end()) || it->second.done)
                        DEFERRED_REPLY_DEBUG("Entry %llu already answered; late failure %u ignored",
                                             static_cast<unsigned long long>(id), error);
                    else if (Answer(it->second, error))
                        _pending.erase(it);
                }

                void Abandon(const uint64_t id)
                {
                    std::lock_guard<std::mutex> guard(_lock);
                    auto it = _pending.find(id);
                    if ((it == _pending.end()) || it->second.done)
                        return;
                    // While starting, Invoke() decides: a start failure must be answered with its own code.
                    if (it->second.starting)
                    {
                        it->second.abandoned = true;
                        DEFERRED_REPLY_DEBUG("Entry %llu released while starting; Invoke() decides how to answer",
                                             static_cast<unsigned long long>(id));
                    }
                    else
                    {
                        DEFERRED_REPLY_DEBUG("Entry %llu released without a result; answering ERROR_UNAVAILABLE",
                                             static_cast<unsigned long long>(id));
                        if (Answer(it->second, Core::ERROR_UNAVAILABLE))
                            _pending.erase(it);
                    }
                }

                size_t DrainLocked(const uint32_t error)
                {
                    size_t answered = 0;
                    for (auto it = _pending.begin(); it != _pending.end();)
                    {
                        if (it->second.done)
                        {
                            ++it;
                            continue;
                        }
                        ++answered;
                        DEFERRED_REPLY_DEBUG("Entry %llu answered by drain with error %u",
                                             static_cast<unsigned long long>(it->first), error);
                        if (Answer(it->second, error))
                            it = _pending.erase(it);
                        else
                            ++it;
                    }
                    return answered;
                }

                bool Answer(Entry& entry, const uint32_t error)
                {
                    string reply;
                    const uint32_t code = entry.onFailure(error, reply);
                    return Send(entry, code, reply);
                }

                // Returns true when the entry has been answered and can be erased;
                // direct entries stay for their waiter.
                bool Send(Entry& entry, const uint32_t code, const string& reply)
                {
                    if (entry.direct)
                    {
                        DEFERRED_REPLY_DEBUG("Entry %llu answered with code %u; waking its direct caller",
                                             static_cast<unsigned long long>(entry.id), code);
                        entry.done = true;
                        entry.code = code;
                        entry.reply = reply;
                        _signal.notify_all();
                        return false;
                    }

                    if (entry.notification)
                    {
                        DEFERRED_REPLY_DEBUG("Entry %llu answered with code %u: request had no id; nothing sent",
                                             static_cast<unsigned long long>(entry.id), code);
                    }
                    else if (_owner != nullptr)
                    {
                        uint32_t sent;
                        if (code == Core::ERROR_NONE)
                        {
                            sent = _owner->Response(entry.context, reply);
                        }
                        else
                        {
                            Core::JSONRPC::Error error;
                            error.SetError(code);
                            if (!reply.empty())
                                error.Text = reply;
                            sent = _owner->Response(entry.context, error);
                        }
                        // Thunder fails the submit when the caller's channel is gone (client disconnected or
                        // timed out); the reply is then dropped, which is harmless.
                        DEFERRED_REPLY_DEBUG("Entry %llu answered with code %u on channel %u id %u: %s; removed",
                                             static_cast<unsigned long long>(entry.id), code,
                                             entry.context.ChannelId(), entry.context.Sequence(),
                                             (sent == Core::ERROR_NONE ? "sent" : "caller gone, reply dropped"));
                    }
                    else
                    {
                        DEFERRED_REPLY_DEBUG("Entry %llu answered with code %u after Close(); not sent",
                                             static_cast<unsigned long long>(entry.id), code);
                    }
                    return true;
                }

            private:
                std::mutex _lock;                   // guards everything below
                std::condition_variable _signal;    // wakes direct callers waiting in Invoke()
                PluginHost::JSONRPC* _owner;        // sends the replies; nullptr after Close()
                Core::IUnknown& _plugin;            // unlike _owner, still valid after Close()
                std::map<uint64_t, Entry> _pending;
                uint64_t _lastId = 0;
            };

            // PendingReply's methods that use Registry are defined here, after Registry: inside PendingReply's
            // class body Registry is still an incomplete type (it needs PendingReply complete itself), so its
            // members cannot be called there.

            inline Core::IUnknown* PendingReply::Plugin() const
            {
                return (_registry != nullptr) ? &_registry->_plugin : nullptr;
            }

            // Each of these empties the PendingReply first, so a second call (or the destructor) does nothing.
            inline void PendingReply::Respond(const string& result)
            {
                if (_registry != nullptr)
                {
                    const std::shared_ptr<Registry> registry = std::move(_registry);
                    registry->Respond(_id, result);
                    WaitUntilStarted();
                }
            }

            inline void PendingReply::Fail(const uint32_t error)
            {
                if (_registry != nullptr)
                {
                    const std::shared_ptr<Registry> registry = std::move(_registry);
                    registry->Fail(_id, error);
                    WaitUntilStarted();
                }
            }

            // Never waits: it runs when the last reference to a callback is released, possibly inside Thunder's
            // COM-RPC administration (with its lock held), which the starter needs to return.
            inline void PendingReply::Abandon()
            {
                if (_registry != nullptr)
                {
                    const std::shared_ptr<Registry> registry = std::move(_registry);
                    registry->Abandon(_id);
                }
            }

            inline void PendingReply::WaitUntilStarted()
            {
                if (_started != nullptr)
                {
                    const std::shared_ptr<StartGate> started = std::move(_started);
                    if (started->Wait())
                        DEFERRED_REPLY_DEBUG("Entry %llu answered before its start returned; waited for the start",
                                             static_cast<unsigned long long>(_id));
                }
            }
        }
    }
}
