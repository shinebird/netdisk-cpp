#pragma once

#include "netdisk-cpp/core/work/Worker.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadTransport.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/asio/uses_executor.hpp>
#include <boost/cobalt/op.hpp>
#include <boost/cobalt/promise.hpp>
#include <boost/cobalt/task.hpp>

namespace netdisk::service::transfer
{
    // Shared 2-part in-flight window and short-tail guarded prefetch helper for full-duplex
    // resumable upload streams (HTTP Upload-Stream and gRPC StreamUpload).
    // All methods except the worker job must be invoked on the connection's executor/strand.
    class StreamWindow
    {
        public:
            static constexpr std::size_t max_inflight = 2;
            static constexpr std::uint64_t short_tail_bytes = 64U * 1024U;

            explicit StreamWindow(Transfer& transfer) : transfer_(transfer)
            {
                cur_off_ = transfer.source_->offset();
                cur_hash_ = transfer.source_->cloneCandidate();
                cur_dig_ = transfer.source_->part();
                cur_blk_ = transfer.source_->takeBlock();
            }

            auto inflight() const -> std::size_t { return inflight_.size(); }
            auto empty() const -> bool { return inflight_.empty(); }
            auto curOffset() const -> std::uint64_t { return cur_off_; }
            auto curData() const -> std::string_view { return {cur_blk_.data(), cur_blk_.size()}; }
            auto curDigest() const -> const std::string& { return cur_dig_; }
            auto nextOffset() const -> std::uint64_t { return cur_off_ + cur_blk_.size(); }
            auto hasNext() const -> bool { return nextOffset() < transfer_.task_.size_; }
            auto canPrefetch() const -> bool
            {
                const auto next = nextOffset();
                return next < transfer_.task_.size_ &&
                       (transfer_.task_.size_ - next) >= short_tail_bytes;
            }

            void pushCurrent()
            {
                inflight_.push_back(Pending{nextOffset(), std::move(cur_hash_), cur_dig_});
            }

            void beginPrefetch(boost::cobalt::executor executor, std::stop_token stop)
            {
                pf_ = std::make_shared<Prefetch>();
                if (!canPrefetch())
                    return;
                pf_->base_ = inflight_.back().hash_.clone();
                const auto next = nextOffset();
                auto* source = transfer_.source_.get();
                auto* workers = &transfer_.workers_;
                auto pf = pf_;
                auto launch = [workers, source, next, pf,
                               stop](boost::asio::executor_arg_t,
                                     boost::cobalt::executor) -> boost::cobalt::promise<void>
                {
                    auto job = [source, next, pf]()
                    {
                        pf->data_ = source->prefetchNext(next, checkpoint_bytes,
                                                         std::move(pf->base_), true);
                        pf->ok_ = true;
                    };
                    try
                    {
                        co_await core::work::run(*workers, core::work::WorkKind::file, job, stop);
                    }
                    catch (...)
                    {
                    }
                };
                pf_task_.emplace(launch(boost::asio::executor_arg, executor));
            }

            auto advance(std::stop_token stop) -> boost::cobalt::task<bool>
            {
                if (pf_task_)
                {
                    co_await *pf_task_;
                    pf_task_.reset();
                }
                if (!hasNext())
                    co_return false;
                const auto next = nextOffset();
                if (!canPrefetch())
                {
                    pf_->base_ = inflight_.back().hash_.clone();
                    auto* source = transfer_.source_.get();
                    auto pf = pf_;
                    auto job = [source, next, pf]()
                    {
                        pf->data_ = source->prefetchNext(next, checkpoint_bytes,
                                                         std::move(pf->base_), true);
                        pf->ok_ = true;
                    };
                    co_await core::work::run(transfer_.workers_, core::work::WorkKind::file, job,
                                             stop);
                }
                if (!pf_->ok_)
                    throw std::runtime_error("Prefetch failed");
                cur_off_ = next;
                cur_blk_ = std::move(std::get<0>(pf_->data_));
                cur_hash_ = std::move(std::get<1>(pf_->data_));
                cur_dig_ = std::move(std::get<2>(pf_->data_));
                pf_.reset();
                co_return true;
            }

            auto waitPrefetch() -> boost::cobalt::task<void>
            {
                if (pf_task_)
                {
                    co_await *pf_task_;
                    pf_task_.reset();
                }
            }

            void acceptAck(std::uint64_t offset, std::string_view prefix)
            {
                if (inflight_.empty() || offset != inflight_.front().end_ ||
                    prefix != inflight_.front().digest_)
                    throw std::runtime_error("Bad stream ACK");
                auto item = std::move(inflight_.front());
                inflight_.pop_front();
                transfer_.source_->acceptStream(item.end_, std::move(item.hash_), item.digest_);
                transfer_.progress("confirmed", offset, offset);
            }

        private:
            struct Pending
            {
                    std::uint64_t end_{};
                    utils::Sha256 hash_;
                    std::string digest_;
            };
            struct Prefetch
            {
                    utils::Sha256 base_;
                    std::tuple<std::vector<char>, utils::Sha256, std::string> data_;
                    bool ok_{};
            };

            Transfer& transfer_;
            std::deque<Pending> inflight_;
            std::uint64_t cur_off_{};
            utils::Sha256 cur_hash_;
            std::string cur_dig_;
            std::vector<char> cur_blk_;
            std::shared_ptr<Prefetch> pf_;
            std::optional<boost::cobalt::promise<void>> pf_task_;
    };
} // namespace netdisk::service::transfer
