#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "axent/core/adapter_registration.hpp"
#include "axent/core/flow_control.hpp"
#include "axent/core/middleware.hpp"
#include "axent/core/route_manager.hpp"

namespace axent {

class Broker {
public:
    Broker(RouteManager& routes, Middleware& middleware, FlowControl& flow_control);
    ~Broker();

    // Compatibility registration borrows the adapter. Its owner must retain
    // it until submitted calls and their asynchronous work have finished.
    void register_adapter(Adapter& adapter);
    void unregister_adapter(const std::string& name);
    ControlResult dispatch(const ControlCommand& command);
    ControlOperationPtr dispatch_async(
        const ControlCommand& command,
        ControlCallOptions options = {});
    // Return the internal scheduling lane for a command. Known logical and
    // legacy selectors are canonicalized to the physical route so aliases
    // cannot execute concurrently against one device. Unknown selectors keep
    // their own deterministic lane for FIFO/error handling.
    std::string route_key(const ControlCommand& command) const;

private:
    RouteManager& routes_;
    Middleware& middleware_;
    FlowControl& flow_control_;
    struct AsyncState;
    std::shared_ptr<AsyncState> async_state_;
    friend class AxentHost;
    struct Binding {
        Adapter* adapter = nullptr;
        std::shared_ptr<const AdapterRegistration> owner;
        bool restrict_methods = false;
        bool available = true;
        bool allows(const std::string& method) const;
    };
    bool register_owned_adapter(const std::string& name, std::shared_ptr<const AdapterRegistration> module,
                                bool restrict_methods, bool available);
    Binding binding(const std::string& name) const;
    ControlOperationPtr dispatch_async(const ControlCommand& command, ControlCallOptions options,
                                       const std::optional<RouteTarget>& expected_target);
    mutable std::mutex adapters_mutex_;
    std::map<std::string, Binding> adapters_;
};

} // namespace axent
