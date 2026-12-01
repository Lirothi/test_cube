#pragma once
#include "rhi/RenderContext.h"
#include <vector>
#include <mutex>
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

class RenderContextPool {
public:
    // Move-only RAII — automatically returns the context to the pool
    class Handle {
    public:
        Handle() = default;
        Handle(RenderContextPool* p, RenderContext* c) : pool_(p), ctx_(c) {}
        Handle(Handle&& o) noexcept { pool_ = o.pool_; ctx_ = o.ctx_; o.pool_ = nullptr; o.ctx_ = nullptr; }
        Handle& operator=(Handle&& o) noexcept {
            if (this != &o) { release_(); pool_ = o.pool_; ctx_ = o.ctx_; o.pool_ = nullptr; o.ctx_ = nullptr; }
            return *this;
        }
        ~Handle() { release_(); }

        RenderContext& ref()             { return *ctx_; }
        const RenderContext& ref() const { return *ctx_; }
        RenderContext* operator->()      { return ctx_; }
        operator const RenderContext&() const { return *ctx_; }

        // Non-copyable
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;
    private:
        void release_() {
            if (pool_ && ctx_) { pool_->Release(ctx_); pool_ = nullptr; ctx_ = nullptr; }
        }
        RenderContextPool* pool_ = nullptr;
        RenderContext*      ctx_  = nullptr;
    };

public:
    Handle Acquire();
    // Architecture plan R18.3: every context ever made (the shared list, the threads' stashes and those in use) -- the
    // `render.ctx` row of the mem: line.
    std::size_t Created() const { return created_.load(std::memory_order_relaxed); }

private:
    friend class Handle;
    void Release(RenderContext* c);

    // A thread keeps up to kTLSCap released contexts without a lock and the rest go to the shared list -- a bound
    // nothing trims, because it is small: 49 contexts in all (~16 KB) through --scene-stress=150, flat from its
    // first seconds (architecture plan R18.3, the mem: line's render.ctx row).
    static constexpr size_t kTLSCap = 64;

    struct TLS {
        std::vector<RenderContext*> stash;
    };
    static thread_local TLS tls_;

    std::mutex mtx_;
    std::vector<RenderContext*> free_;
    std::vector<std::unique_ptr<RenderContext>> all_;
    std::atomic<std::size_t> created_{ 0 };
};