#pragma once

#include <functional>

#include "axent/core/control_operation.hpp"

namespace axent {

// Adapter-side producer. Keep the SDK callback and its captured resources
// alive until the native operation has quiesced, including after cancellation.
// Completion and cancellation race safely; only the first terminal result wins.
class ControlOperationSource final {
public:
    using CancelHandler = std::function<void()>;
    using CompletionHandler = std::function<void(const ControlResult&)>;

    explicit ControlOperationSource(CancelHandler cancel_handler = {});

    ControlOperationPtr operation() const;
    bool complete(ControlResult result) const;
    void on_complete(CompletionHandler handler) const;
    void set_cancel_handler(CancelHandler handler) const;
    bool cancellation_requested() const noexcept;
    static void observe(const ControlOperationPtr& operation,
                        CompletionHandler handler);

private:
    std::shared_ptr<ControlOperation::State> state_;
    ControlOperationPtr operation_;
};

} // namespace axent
