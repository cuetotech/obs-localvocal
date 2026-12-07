#pragma once

#include "caption-layout.h"
#include "caption-audit-types.h"
#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace localvocal {
// One translator preserves submission order. Presentation has its own thread so reading
// time never holds up inference/network work. Neither worker needs an OBS filter pointer.
template<class Context> class TranslationCaptionPipeline {
public:
	using Clock = std::chrono::steady_clock;
	using Cancel = std::shared_ptr<std::atomic<bool>>;
	using Publish = std::function<void(const std::string &)>;
	struct Request {
		std::string cache_key;
		std::function<std::string(Cancel, long)> translate;
		Publish publish;
		Context context;
		bool final = true;
		// Empty identity disables grouping; callers must identify the actual destination and language pair.
		std::string grouping_key;
		CaptionAuditTrace audit;
		// Optional source-update acknowledgement for audit only. Existing callbacks remain valid.
		std::shared_ptr<std::atomic<bool>> publish_ack;
		bool completion_only = false; // Legacy adapter delivers partials and finals.
	};
	struct Completion {
		uint64_t sequence;
		Context context;
		std::string text;
		std::chrono::milliseconds queue_time, translation_time;
		Clock::time_point expires_at;
		bool completion_only;
	};
	struct Stats {
		uint64_t submitted = 0, translated = 0, cached = 0, failed = 0, expired = 0,
			 rejected = 0, archive_overflow = 0;
		size_t pending = 0, ready = 0;
		uint64_t grouped = 0; // Additional finalized entries displayed in a shared page.
	};

	TranslationCaptionPipeline()
	{
		worker_ = std::thread([this] { translate_loop(); });
		try {
			presenter_ = std::thread([this] { present_loop(); });
		} catch (...) {
			{
				std::lock_guard<std::mutex> lock(mutex_);
				stopping_ = true;
			}
			cv_.notify_all();
			worker_.join();
			throw;
		}
	}
	~TranslationCaptionPipeline() { stop(); }
	TranslationCaptionPipeline(const TranslationCaptionPipeline &) = delete;
	TranslationCaptionPipeline &operator=(const TranslationCaptionPipeline &) = delete;

	void configure(CaptionOptions options, std::function<void()> control = {})
	{
		std::lock_guard<std::mutex> lock(mutex_);
		invalidate_locked();
		options.capacity = std::max<size_t>(1, options.capacity);
		options_ = options;
		control_ = std::move(control);
		cv_.notify_all();
	}
	void reset()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		invalidate_locked();
	}
	void stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (stopping_)
				return;
			stopping_ = true;
			invalidate_locked();
		}
		cv_.notify_all();
		if (worker_.joinable())
			worker_.join();
		if (presenter_.joinable())
			presenter_.join();
	}
	bool submit(Request request)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const auto sequence = ++next_sequence_;
		const auto submitted = Clock::now();
		if (stopping_ || pending_.size() >= options_.capacity) {
			emit_caption_audit(request.audit, "submission_rejected", sequence, generation_, submitted, {}, true);
			++stats_.rejected;
			++group_barrier_; // Never merge across a rejected submission.
			return false;
		}
		// Only pending partials are coalesced. Never discard a final as a duplicate phrase.
		if (!request.final) {
			for (auto it = pending_.begin(); it != pending_.end();) {
				if (!it->request.final) {
					emit_caption_audit(it->request.audit, "partial_superseded", it->sequence,
							   it->generation, it->submitted);
					it = pending_.erase(it);
				}
				else
					++it;
			}
		}
		emit_caption_audit(request.audit, "submitted", sequence, generation_, submitted, {}, true);
		pending_.push_back(
			{sequence, generation_, submitted, std::move(request), group_barrier_});
		++stats_.submitted;
		cv_.notify_all();
		return true;
	}
	std::vector<Completion> take_completed()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		std::vector<Completion> result;
		while (!completed_.empty()) {
			result.push_back(std::move(completed_.front()));
			completed_.pop_front();
		}
		return result;
	}
	Stats stats() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto result = stats_;
		result.pending = pending_.size();
		result.ready = ready_.size();
		return result;
	}

private:
	struct Work {
		uint64_t sequence, generation;
		Clock::time_point submitted;
		Request request;
		uint64_t group_barrier;
	};
	struct Ready {
		uint64_t generation;
		Clock::time_point submitted;
		std::vector<std::string> pages;
		Publish publish;
		uint64_t sequence, group_barrier;
		bool final;
		std::string grouping_key, original;
		CaptionAuditTrace audit;
		std::shared_ptr<std::atomic<bool>> publish_ack;
		std::vector<uint64_t> audit_members;
	};
	void invalidate_locked()
	{
		cancel_->store(true);
		cancel_ = std::make_shared<std::atomic<bool>>(false);
		++generation_;
		for (const auto &work : pending_)
			emit_caption_audit(work.request.audit, "cancelled_pending", work.sequence,
					   work.generation, work.submitted);
		for (const auto &ready : ready_)
			emit_caption_audit(ready.audit, "cancelled_ready", ready.sequence,
					   ready.generation, ready.submitted);
		pending_.clear();
		ready_.clear();
		completed_.clear();
		last_key_.clear();
		last_result_.clear();
		if (clear_) {
			try {
				clear_("");
			} catch (...) {
				++stats_.failed;
			}
			clear_ = {};
		}
		cv_.notify_all();
	}
	void translate_loop()
	{
		std::unique_lock<std::mutex> lock(mutex_);
		while (!stopping_) {
			cv_.wait(lock, [this] { return stopping_ || control_ || !pending_.empty(); });
			if (stopping_)
				break;
			// Lifecycle work has priority and executes without the queue mutex.
			if (control_) {
				auto control = std::move(control_);
				control_ = {};
				lock.unlock();
				bool failed = false;
				try { control(); } catch (...) { failed = true; }
				lock.lock();
				if (failed)
					++stats_.failed;
				continue;
			}
			auto work = std::move(pending_.front());
			pending_.pop_front();
			const auto started = Clock::now();
			const auto options = options_;
			const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
				started - work.submitted);
			if (age >= options.max_age) {
				emit_caption_audit(work.request.audit, "expired_before_translation", work.sequence,
						   work.generation, work.submitted, {}, false, nullptr, age.count());
				++stats_.expired;
				continue;
			}
			emit_caption_audit(work.request.audit, "translation_started", work.sequence,
					   work.generation, work.submitted, {}, false, nullptr, age.count());
			auto cancel = cancel_;
			std::string result;
			bool was_cached = false;
			if (!work.request.cache_key.empty() &&
			    work.request.cache_key == last_key_) {
				result = last_result_;
				++stats_.cached;
				was_cached = true;
			} else {
				lock.unlock();
				try {
					result = work.request.translate(
						cancel,
						static_cast<long>((options.max_age - age).count()));
				} catch (
					...) { /* failed sequence is terminal; next request must progress */
				}
				lock.lock();
			}
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				Clock::now() - started).count();
			if (stopping_ || work.generation != generation_) {
				emit_caption_audit(work.request.audit, "cancelled_translation", work.sequence,
						   work.generation, work.submitted, {}, false, nullptr,
						   age.count(), elapsed, was_cached, true);
				continue;
			}
			if (result.empty()) {
				emit_caption_audit(work.request.audit, "translation_failed", work.sequence,
						   work.generation, work.submitted, {}, false, nullptr,
						   age.count(), elapsed, was_cached, true);
				++stats_.failed;
				continue;
			}
			// Commit the key/result together only after success. Reset invalidates both.
			last_key_ = work.request.cache_key;
			last_result_ = result;
			++stats_.translated;
			emit_caption_audit(work.request.audit, "translation_completed", work.sequence,
					   work.generation, work.submitted, result, false, nullptr,
					   age.count(), elapsed, was_cached, true);
			if (work.request.final || work.request.completion_only) {
				if (completed_.size() == options.capacity) {
					++stats_.archive_overflow;
					emit_caption_audit(work.request.audit, "archive_overflow", work.sequence,
							   work.generation, work.submitted);
				} else {
					completed_.push_back({work.sequence,
							      std::move(work.request.context),
							      result, age,
							      std::chrono::duration_cast<
								      std::chrono::milliseconds>(
								      Clock::now() - started),
								      work.submitted + options.max_age, work.request.completion_only});
				}
			}
			if (work.request.completion_only)
				continue;
			if (Clock::now() - work.submitted >= options.max_age ||
			    ready_.size() == options.capacity) {
				emit_caption_audit(work.request.audit,
						   ready_.size() == options.capacity ? "ready_queue_full" : "expired_after_translation",
						   work.sequence, work.generation, work.submitted);
				++stats_.expired;
			} else {
				auto pages = options.readable
						     ? caption_pages(result, options.line_chars)
						     : std::vector<std::string>{result};
				ready_.push_back({work.generation, work.submitted, std::move(pages),
						  std::move(work.request.publish), work.sequence, work.group_barrier,
						  work.request.final, std::move(work.request.grouping_key),
						  std::move(result), std::move(work.request.audit),
						  std::move(work.request.publish_ack), {}});
			}
			cv_.notify_all();
		}
	}
	void present_loop()
	{
		std::unique_lock<std::mutex> lock(mutex_);
		while (!stopping_) {
			cv_.wait(lock, [this] { return stopping_ || !ready_.empty(); });
			if (stopping_)
				break;
			auto ready = std::move(ready_.front());
			ready_.pop_front();
			const auto options = options_;
			const auto first_sequence = ready.sequence;
			if (ready.audit) {
				try { ready.audit_members.push_back(first_sequence); }
				catch (...) { ready.audit.sink->note_drop(); }
			}
			// Only merge entries already ready at this scheduling opportunity.
			// Never wait for a network result, cross a reset/destination/language
			// boundary, skip an intervening sequence, or revive expired speech.
			if (options.readable && options.adaptive_grouping && ready.final &&
			    !ready.grouping_key.empty() && ready.pages.size() == 1 &&
			    ready.generation == generation_ && Clock::now() - ready.submitted < options.max_age) {
				for (size_t count = 1; count < kMaxCaptionGroupSegments && !ready_.empty();
				     ++count) {
					const auto &next = ready_.front();
					if (!next.final || next.generation != ready.generation ||
					    next.group_barrier != ready.group_barrier ||
					    next.sequence != ready.sequence + 1 ||
					    next.grouping_key != ready.grouping_key ||
					    next.pages.size() != 1 ||
					    Clock::now() - next.submitted >= options.max_age)
						break;
					std::string joined, page;
					if (!try_group_caption(ready.original, next.original, options, joined, page))
						break;
					ready.original = std::move(joined);
					ready.pages.front() = std::move(page);
					if (ready.audit) {
						try { ready.audit_members.push_back(next.sequence); }
						catch (...) { ready.audit.sink->note_drop(); }
					}
					ready.sequence = next.sequence;
					ready.submitted = std::min(ready.submitted, next.submitted);
					ready_.pop_front();
					++stats_.grouped;
				}
			}
			int64_t page_index = 0;
			const auto page_count = static_cast<int64_t>(ready.pages.size());
			for (const auto &page : ready.pages) {
				if (stopping_ || ready.generation != generation_) {
					emit_caption_audit(ready.audit, "cancelled_presentation", first_sequence,
							   ready.generation, ready.submitted, {}, false, &ready.audit_members,
							   -1, -1, false, false, page_index, page_count);
					break;
				}
				if (Clock::now() - ready.submitted >= options.max_age) {
					emit_caption_audit(ready.audit, "expired_presentation", first_sequence,
							   ready.generation, ready.submitted, {}, false, &ready.audit_members,
							   -1, -1, false, false, page_index, page_count);
					++stats_.expired;
					break;
				}
				// Publish/clear are serialized with reset. These callbacks must not re-enter this object.
				try {
					if (ready.publish_ack)
						ready.publish_ack->store(false);
					ready.publish(page);
				} catch (...) {
					emit_caption_audit(ready.audit, "publication_failed", first_sequence,
							   ready.generation, ready.submitted, {}, false, &ready.audit_members,
							   -1, -1, false, false, page_index, page_count);
					++stats_.failed;
					break;
				}
				clear_ = ready.publish;
				const auto dwell = options.readable ? caption_dwell(page, options) : options.max_dwell;
				const auto published = Clock::now();
				const auto until = published + dwell;
				const bool acknowledged = ready.publish_ack && ready.publish_ack->load();
				emit_caption_audit(ready.audit,
						   acknowledged ? "page_source_updated" : "page_publication_unconfirmed",
						   first_sequence, ready.generation, ready.submitted, page, false,
						   &ready.audit_members, -1, -1, false, false, page_index, page_count,
						   dwell.count());
				cv_.wait_until(lock, until, [this, &ready, &options] {
					return stopping_ || ready.generation != generation_ ||
					       (!options.readable && !ready_.empty());
				});
				const auto actual = std::chrono::duration_cast<std::chrono::milliseconds>(
					Clock::now() - published).count();
				const bool interrupted = stopping_ || ready.generation != generation_;
				emit_caption_audit(ready.audit, interrupted ? "page_dwell_cancelled" : "page_dwell_ended", first_sequence,
						   ready.generation, ready.submitted, {}, false, &ready.audit_members,
						   -1, -1, false, false, page_index, page_count, dwell.count(), actual);
				++page_index;
			}
			if (ready.generation == generation_ && clear_ &&
			    (options.readable || ready_.empty())) {
				try {
					clear_("");
				} catch (...) {
					++stats_.failed;
				}
				clear_ = {};
			}
		}
	}

	mutable std::mutex mutex_;
	std::condition_variable cv_;
	bool stopping_ = false;
	uint64_t generation_ = 0, next_sequence_ = 0, group_barrier_ = 0;
	Cancel cancel_ = std::make_shared<std::atomic<bool>>(false);
	CaptionOptions options_;
	Stats stats_;
	std::function<void()> control_;
	std::deque<Work> pending_;
	std::deque<Ready> ready_;
	std::deque<Completion> completed_;
	std::string last_key_, last_result_;
	Publish clear_;
	std::thread worker_, presenter_;
};
// Retain source compatibility with the existing cloud adapter.
template<class Context> using CloudCaptionPipeline = TranslationCaptionPipeline<Context>;
} // namespace localvocal
