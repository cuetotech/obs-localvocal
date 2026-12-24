#pragma once

#include "caption-layout.h"
#include "caption-audit-types.h"
#include <algorithm>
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
template<class Context> class CloudCaptionPipeline {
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
	};
	struct Completion {
		uint64_t sequence;
		Context context;
		std::string text;
		std::chrono::milliseconds queue_time, translation_time;
	};
	struct Stats {
		uint64_t submitted = 0, translated = 0, cached = 0, failed = 0, expired = 0,
			 rejected = 0, archive_overflow = 0;
		size_t pending = 0, ready = 0;
		uint64_t grouped = 0; // Additional finalized entries displayed in a shared page.
	};

	CloudCaptionPipeline()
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
	~CloudCaptionPipeline() { stop(); }
	CloudCaptionPipeline(const CloudCaptionPipeline &) = delete;
	CloudCaptionPipeline &operator=(const CloudCaptionPipeline &) = delete;

	void configure(CaptionOptions options)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		invalidate_locked();
		options.capacity = std::max<size_t>(1, options.capacity);
		options_ = options;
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
		const auto reject = [&] {
			emit_caption_audit(request.audit, "submission_rejected", sequence, generation_, submitted, {}, true);
			++stats_.rejected;
			++group_barrier_; // Never merge across a rejected submission.
			return false;
		};
		if (stopping_)
			return reject();

		// Only pending partials are coalesced. Never discard a final as a duplicate phrase.
		// Coalesce before checking capacity so a newer partial can replace a queued one.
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
		// Prefer a finalized segment over an expendable pending partial at capacity.
		// Keep the surviving work in submission order; never evict a final or in-flight work.
		if (request.final && pending_.size() >= options_.capacity) {
			auto partial = std::find_if(pending_.begin(), pending_.end(),
						    [](const Work &work) { return !work.request.final; });
			if (partial != pending_.end()) {
				emit_caption_audit(partial->request.audit, "partial_evicted_for_final",
						   partial->sequence, partial->generation, partial->submitted);
				pending_.erase(partial);
			}
		}
		if (pending_.size() >= options_.capacity)
			return reject();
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
	void clear_display_locked()
	{
		if (clear_) {
			try {
				clear_("");
			} catch (...) {
				++stats_.failed;
			}
			clear_ = {};
		}
	}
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
		clear_display_locked();
		cv_.notify_all();
	}
	void translate_loop()
	{
		std::unique_lock<std::mutex> lock(mutex_);
		while (!stopping_) {
			cv_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
			if (stopping_)
				break;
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
			if (work.request.final) {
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
								      Clock::now() - started)});
				}
			}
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
			bool last_page_published = false;
			int64_t page_index = 0;
			const auto page_count = static_cast<int64_t>(ready.pages.size());
			for (const auto &page : ready.pages) {
				last_page_published = false;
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
				last_page_published = !ready.publish_ack || acknowledged;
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
			if (ready.generation == generation_ && clear_) {
				if (options.readable) {
					// Preserve the complete page only across an immediately ready,
					// valid successor to the identical destination/language pair.
					// No extra hold time, network wait, shortened dwell or rolling
					// text. The next loop still rechecks expiry before publication.
					const bool replace_directly = last_page_published &&
						!ready.grouping_key.empty() && !ready_.empty() &&
						ready_.front().generation == generation_ &&
						ready_.front().grouping_key == ready.grouping_key &&
						!ready_.front().pages.empty() &&
						static_cast<bool>(ready_.front().publish) &&
						Clock::now() - ready_.front().submitted < options.max_age;
					if (!replace_directly)
						clear_display_locked();
				} else if (ready_.empty()) {
					clear_display_locked();
				}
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
	std::deque<Work> pending_;
	std::deque<Ready> ready_;
	std::deque<Completion> completed_;
	std::string last_key_, last_result_;
	Publish clear_;
	std::thread worker_, presenter_;
};
} // namespace localvocal
