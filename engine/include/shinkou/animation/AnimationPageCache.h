#pragma once

#include "shinkou/animation/AnimationStream.h"
#include "shinkou/jobs/JobSystem.h"
#include <istream>
#include <mutex>

namespace shinkou::animation {

// Keep this object alive while an Animator borrows its timeline. Independent
// clips own independent seekable inputs. At most one job touches each input.
class AnimationPageCache final : public std::enable_shared_from_this<AnimationPageCache> {
  public:
    enum class Request { Ready, Queued, Busy, Invalid, Failed };

    // Read metadata at asset load time. A reload creates an independent cache,
    // so late completions from the old asset cannot publish into the new one.
    static std::shared_ptr<AnimationPageCache> open(std::unique_ptr<std::istream> source,
                                                   std::shared_ptr<const Skeleton> rig) {
        if (!source || !rig)
            return {};
        auto result = std::shared_ptr<AnimationPageCache>(new AnimationPageCache);
        if (!result->stream_.open(*source, *rig))
            return {};
        result->source_ = std::move(source);
        result->rig_ = std::move(rig);
        return result;
    }

    static std::shared_ptr<AnimationPageCache> open(std::unique_ptr<std::istream> source) {
        if (!source)
            return {};
        auto result = std::shared_ptr<AnimationPageCache>(new AnimationPageCache);
        if (!result->stream_.open(*source))
            return {};
        result->source_ = std::move(source);
        return result;
    }

    const AnimationStream &stream() const noexcept { return stream_; }
    const Skeleton &skeleton() const noexcept { return *stream_.skeleton(); }

    std::shared_ptr<const AnimationPage> acquire(float time) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto &page : pages_)
            if (page && page->covers(time))
                return page;
        return {};
    }

    // Request the current page before requesting lookahead. Retry Busy next
    // frame. Repeated requests for the same pending page never enqueue work.
    Request request(jobs::JobSystem &jobs, float time) {
        const auto number = stream_.page_index(time);
        if (number == stream_.page_count())
            return Request::Invalid;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (const auto &page : pages_)
                if (page && page->covers(time))
                    return Request::Ready;
            if (failed_ == number)
                return Request::Failed;
            if (loading_ != none)
                return loading_ == number && !cancelled_ ? Request::Queued : Request::Busy;
            loading_ = number;
            cancelled_ = false;
        }
        try {
            jobs.submit([self = shared_from_this(), time] { self->read(time); });
        } catch (...) {
            const std::lock_guard<std::mutex> lock(mutex_);
            loading_ = none;
            throw;
        }
        return Request::Queued;
    }

    // Suppress publication, keep the last good pages, and allow failed reads
    // to be retried. Never wait for OS reads or worker completion on this path.
    void cancel() {
        const std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        failed_ = none;
    }

  private:
    AnimationPageCache() = default;
    static constexpr auto none = (std::numeric_limits<std::size_t>::max)();
    std::unique_ptr<std::istream> source_;
    std::shared_ptr<const Skeleton> rig_;
    AnimationStream stream_;
    mutable std::mutex mutex_;
    std::shared_ptr<const AnimationPage> pages_[2];
    std::size_t loading_{none}, failed_{none};
    bool cancelled_{};

    void read(float time) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (cancelled_) {
                loading_ = none;
                return;
            }
        }
        std::shared_ptr<const AnimationPage> decoded;
        try {
            auto page = std::make_shared<AnimationPage>();
            if (stream_.load(*source_, time, *page))
                decoded = std::move(page);
        } catch (...) {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (!cancelled_)
                failed_ = loading_;
            loading_ = none;
            throw;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!cancelled_) {
            if (decoded) {
                pages_[1].swap(pages_[0]);
                pages_[0].swap(decoded); // release the evicted page outside the lock
            } else {
                failed_ = loading_;
            }
        }
        loading_ = none;
    }
};
} // namespace shinkou::animation
