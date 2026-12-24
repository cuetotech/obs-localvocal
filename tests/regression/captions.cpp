#include "../../src/captions/cloud-caption-pipeline.h"
#include "../../src/translation/cloud-translation/translation-cloud.h"
#include <iostream>
#include <stdexcept>

using namespace std::chrono_literals;
using Pipeline = localvocal::CloudCaptionPipeline<int>;
int checks = 0;
void check(bool condition, const char *message)
{
	++checks;
	if (!condition)
		throw std::runtime_error(message);
}
template<class F> void eventually(F condition)
{
	const auto until = Pipeline::Clock::now() + 2s;
	while (!condition()) {
		if (Pipeline::Clock::now() > until)
			throw std::runtime_error("asynchronous test deadline");
		std::this_thread::sleep_for(1ms);
	}
}
struct Screen {
	std::mutex mutex;
	std::vector<std::pair<std::string, Pipeline::Clock::time_point>> shown;
	std::vector<std::string> updates;
	void publish(const std::string &text)
	{
		std::lock_guard<std::mutex> lock(mutex);
		updates.push_back(text);
		if (!text.empty())
			shown.push_back({text, Pipeline::Clock::now()});
	}
	std::vector<std::string> history()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return updates;
	}
	size_t count()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return shown.size();
	}
};
Pipeline::Request request(int id, Screen &screen, std::string text)
{
	Pipeline::Request r;
	r.context = id;
	r.cache_key = text;
	r.translate = [text](auto, long) {
		return text;
	};
	r.publish = [&screen](const auto &caption) {
		screen.publish(caption);
	};
	return r;
}
struct RecordingAudit final : localvocal::CaptionAuditSink {
	std::mutex mutex;
	std::vector<localvocal::CaptionAuditEvent> events;
	std::atomic<uint64_t> lost{0};
	void enqueue(localvocal::CaptionAuditEvent event) noexcept override
	{
		try {
			std::lock_guard<std::mutex> lock(mutex);
			events.push_back(std::move(event));
		} catch (...) { note_drop(); }
	}
	void note_drop() noexcept override { ++lost; }
	bool has(const std::string &kind, uint64_t sequence)
	{
		std::lock_guard<std::mutex> lock(mutex);
		for (const auto &event : events)
			if (event.kind && kind == event.kind && event.sequence == sequence)
				return true;
		return false;
	}
	bool group(const std::vector<uint64_t> &members)
	{
		std::lock_guard<std::mutex> lock(mutex);
		for (const auto &event : events)
			if (event.kind && std::string(event.kind) == "page_source_updated" &&
			    event.members == members && event.planned_dwell_ms >= 0)
				return true;
		return false;
	}
};
void add_audit(Pipeline::Request &r, const std::shared_ptr<RecordingAudit> &sink,
	       const std::string &provider)
{
	auto source = std::make_shared<localvocal::CaptionAuditSource>();
	source->filter_instance = 7;
	source->provider = provider;
	r.audit = {sink, std::move(source), std::make_shared<localvocal::CaptionAuditUsage>()};
	r.publish_ack = std::make_shared<std::atomic<bool>>(false);
	auto publish = std::move(r.publish);
	r.publish = [publish = std::move(publish), ack = r.publish_ack](const std::string &text) {
		publish(text);
		ack->store(true);
	};
}
std::string without_space(std::string text)
{
	text.erase(std::remove_if(text.begin(), text.end(),
				  [](char c) {
					  return c == ' ' || c == '\n' || c == '\r' || c == '\t';
				  }),
		   text.end());
	return text;
}
int main()
{
	try {
		localvocal::CaptionOptions o;
		check(localvocal::caption_dwell("short", o) == 3s, "minimum dwell");
		check(localvocal::caption_dwell(std::string(80, 'x'), o) == 5s,
		      "length-based dwell");
		check(localvocal::caption_dwell(std::string(200, 'x'), o) == 6s, "maximum dwell");
		check(localvocal::caption_pages(" \t\r\n", 42).empty(), "whitespace caption");
		for (const std::string &text :
		     {std::string(125, 'x'),
		      std::string(
			      "God has prepared a path for us, even when we cannot see it. Do not fear."),
		      std::string(
			      "하나님은 우리와 함께 계십니다. Jesus said: ‘Do not fear.’ 😀😀😀")}) {
			std::string rebuilt;
			for (const auto &page : localvocal::caption_pages(text, 24)) {
				check(std::count(page.begin(), page.end(), '\n') <= 1,
				      "two-line page");
				size_t start = 0;
				do {
					auto end = page.find('\n', start);
					check(localvocal::visible_characters(
						      page.substr(start, end - start)) <= 24,
					      "Unicode line width");
					if (end == std::string::npos)
						break;
					start = end + 1;
				} while (start < page.size());
				rebuilt += page;
			}
			check(without_space(rebuilt) == without_space(text),
			      "preserve words and Unicode bytes");
		}
		{
			localvocal::CaptionOptions grouped;
			grouped.readable = true;
			grouped.adaptive_grouping = true;
			grouped.line_chars = 46;
			grouped.chars_per_second = 17;
			grouped.min_dwell = 1500ms;
			grouped.max_dwell = 6000ms;
			std::string joined, page;
			check(localvocal::try_group_caption("Amen.", "Hallelujah!", grouped, joined, page),
			      "short finalized translations share one readable page");
			check(joined == "Amen. Hallelujah!" && without_space(page) == without_space(joined),
			      "grouping preserves source output order and all non-space bytes");
			check(!localvocal::try_group_caption(std::string(90, 'x'), "long next text", grouped,
							    joined, page),
			      "no grouping beyond two-line limit");
			grouped.max_dwell = 1500ms;
			check(!localvocal::try_group_caption("12345678901234567890", "12345678901234567890",
							    grouped, joined, page),
			      "no shortening grouped reading dwell using max clamp");
			grouped.max_dwell = 6000ms;
			grouped.adaptive_grouping = false;
			check(!localvocal::try_group_caption("Amen.", "Hallelujah!", grouped, joined, page),
			      "grouping can be disabled");
		}
		{
			Screen screen;
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.readable = true;
			opts.adaptive_grouping = true;
			opts.line_chars = 46;
			opts.chars_per_second = 25;
			opts.min_dwell = 400ms;
			opts.max_dwell = 800ms;
			p.configure(opts);
			auto sink = std::make_shared<RecordingAudit>();
			auto first = request(1, screen, "first");
			add_audit(first, sink, "openai");
			first.grouping_key = "same";
			check(p.submit(std::move(first)), "submit visible caption");
			eventually([&] { return screen.count() == 1; });
			auto second = request(2, screen, "A");
			auto third = request(3, screen, "B");
			auto fourth = request(4, screen, "C");
			auto fifth = request(5, screen, "D");
			add_audit(second, sink, "openai");
			add_audit(third, sink, "openai");
			add_audit(fourth, sink, "openai");
			add_audit(fifth, sink, "openai");
			second.grouping_key = third.grouping_key = fourth.grouping_key = fifth.grouping_key = "same";
			check(p.submit(std::move(second)) && p.submit(std::move(third)) &&
			      p.submit(std::move(fourth)) && p.submit(std::move(fifth)), "queue four finals");
			eventually([&] { return screen.count() == 3; });
			{
				std::lock_guard<std::mutex> lock(screen.mutex);
				check(screen.shown[0].first == "first" && screen.shown[1].first == "A B C" &&
				      screen.shown[2].first == "D", "group at most three in order, no mid-page changes");
			}
			check(p.stats().grouped == 2 && p.take_completed().size() == 5,
			      "grouping count and separate per-request archive");
			eventually([&] { return sink->group({2, 3, 4}); });
			check(sink->has("translation_started", 2) && sink->has("translation_completed", 3) &&
			      sink->has("translation_completed", 4), "each grouped segment retains its own translation lifecycle");
			check(sink->lost == 0, "audit capture without loss");
		}
		{
			Screen screen;
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.readable = true;
			opts.min_dwell = opts.max_dwell = 400ms;
			p.configure(opts);
			auto a = request(1, screen, "Page A");
			auto b = request(2, screen, "Page B");
			a.grouping_key = b.grouping_key = "same destination and language";
			check(p.submit(std::move(a)), "first seamless page submitted");
			eventually([&] { return screen.count() == 1; });
			check(p.submit(std::move(b)), "next seamless page submitted");
			eventually([&] { return p.stats().ready == 1; });
			eventually([&] { return screen.count() == 2; });
			const auto h = screen.history();
			check(h.size() >= 2 && h[0] == "Page A" && h[1] == "Page B",
			      "ready same-destination page directly replaces without blank update");
			{
				std::lock_guard<std::mutex> lock(screen.mutex);
				check(screen.shown[1].second - screen.shown[0].second >= 400ms,
				      "seamless replacement preserves complete reading dwell");
			}
			eventually([&] { return screen.history().size() == 3; });
			check(screen.history() == std::vector<std::string>{"Page A", "Page B", ""},
			      "idle clears after last full dwell");
		}
		{
			Screen old_screen, new_screen;
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.readable = true;
			opts.min_dwell = opts.max_dwell = 400ms;
			p.configure(opts);
			auto a = request(1, old_screen, "Old destination");
			auto b = request(2, new_screen, "New destination");
			a.grouping_key = "old";
			b.grouping_key = "new";
			check(p.submit(std::move(a)), "old destination submitted");
			eventually([&] { return old_screen.count() == 1; });
			check(p.submit(std::move(b)), "new destination submitted");
			eventually([&] { return p.stats().ready == 1; });
			eventually([&] { return new_screen.count() == 1; });
			check(old_screen.history() == std::vector<std::string>{"Old destination", ""},
			      "different destination must clear old text");
			p.reset();
			check(new_screen.history() == std::vector<std::string>{"New destination", ""},
			      "reset immediately clears visible replacement");
		}
		{
			Screen screen;
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.readable = true;
			opts.min_dwell = opts.max_dwell = 400ms;
			opts.max_age = 200ms;
			p.configure(opts);
			auto a = request(1, screen, "Current");
			auto b = request(2, screen, "Expired");
			a.grouping_key = b.grouping_key = "same";
			check(p.submit(std::move(a)), "current page submitted");
			eventually([&] { return screen.count() == 1; });
			check(p.submit(std::move(b)), "expiring page submitted");
			eventually([&] { return p.stats().ready == 1; });
			eventually([&] { return p.stats().expired == 1; });
			check(screen.history() == std::vector<std::string>{"Current", ""},
			      "expired successor does not retain stale page or flash stale text");
		}
		{
			Screen screen;
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.readable = true;
			opts.min_dwell = opts.max_dwell = 400ms;
			p.configure(opts);
			auto a = request(1, screen, "Current");
			auto b = request(2, screen, "Cannot publish");
			a.grouping_key = b.grouping_key = "same";
			b.publish = [](const std::string &) { throw std::runtime_error("injected publication failure"); };
			check(p.submit(std::move(a)), "current page submitted before failing successor");
			eventually([&] { return screen.count() == 1; });
			check(p.submit(std::move(b)), "failing successor submitted");
			eventually([&] { return p.stats().ready == 1; });
			eventually([&] { return p.stats().failed == 1; });
			check(screen.history() == std::vector<std::string>{"Current", ""},
			      "failed replacement clears prior visible page");
		}
		check(!localvocal::backend_requires_reload(0, 0, false, false),
		      "unchanged backend");
		check(localvocal::backend_requires_reload(-1, 0, false, false), "CPU to CUDA");
		check(localvocal::backend_requires_reload(0, -1, false, false), "CUDA to CPU");
		check(localvocal::backend_requires_reload(0, 0, false, true), "flash change");
		CloudTranslatorConfig config;
		config.provider = "google";
		config.access_key = "test-only";
		auto key = cloud_cache_key(config, "ko", "en", "same");
		check(key != cloud_cache_key(config, "ko", "es", "same"), "target-aware cache");
		config.access_key = "another-test-key";
		check(key != cloud_cache_key(config, "ko", "en", "same"), "credential-aware cache");

		{
			Screen screen;
			Pipeline p;
			o.readable = true;
			o.min_dwell = 50ms;
			o.max_dwell = 80ms;
			p.configure(o);
			std::atomic<bool> release{false}, started{false}, second_started{false};
			auto first = request(1, screen, "first");
			first.translate = [&](auto cancelled, long) {
				started = true;
				while (!release && !cancelled->load())
					std::this_thread::sleep_for(1ms);
				return "first";
			};
			auto second = request(2, screen, "second");
			second.translate = [&](auto, long) {
				second_started = true;
				return "second";
			};
			check(p.submit(std::move(first)), "submit first");
			eventually([&] { return started.load(); });
			check(p.submit(std::move(second)), "submit second");
			check(!second_started, "one in-flight request; no completion reordering");
			release = true;
			eventually([&] { return screen.count() == 2; });
			{
				std::lock_guard<std::mutex> lock(screen.mutex);
				check(screen.shown[0].first == "first" &&
					      screen.shown[1].first == "second",
				      "sermon order");
				check(screen.shown[1].second - screen.shown[0].second >= 50ms,
				      "new response cannot shorten dwell");
			}
			auto completed = p.take_completed();
			check(completed.size() == 2 && completed[0].context == 1 &&
				      completed[1].context == 2,
			      "archive independent of dwell");
		}
		{
			Screen screen;
			Pipeline p;
			o.readable = false;
			p.configure(o);
			std::atomic<int> calls{0};
			auto repeated = request(1, screen, "same");
			repeated.translate = [&](auto, long) -> std::string {
				if (++calls == 1)
					throw std::runtime_error("injected failure");
				return "correct repeated phrase";
			};
			p.submit(repeated);
			eventually([&] { return p.stats().failed == 1; });
			p.submit(repeated);
			eventually([&] { return p.stats().translated == 1; });
			repeated.context = 2;
			p.submit(repeated);
			eventually([&] { return p.stats().translated == 2; });
			check(calls == 2 && p.stats().cached == 1,
			      "failure then repeat retries; success cached atomically");
			check(p.take_completed().size() == 2,
			      "legitimate repeated finals retained");
			p.reset();
			p.submit(repeated);
			eventually([&] { return calls == 3; });
			check(calls == 3, "reset invalidates cache");
		}
		{
			Screen screen;
			Pipeline p;
			o.capacity = 2;
			p.configure(o);
			std::atomic<bool> started{false};
			auto blocked = request(1, screen, "old session");
			blocked.translate = [&](auto cancelled, long) {
				started = true;
				while (!cancelled->load())
					std::this_thread::sleep_for(1ms);
				return "stale response";
			};
			p.submit(std::move(blocked));
			eventually([&] { return started.load(); });
			check(p.submit(request(2, screen, "pending 1")), "first pending");
			check(p.submit(request(3, screen, "pending 2")), "second pending");
			check(!p.submit(request(4, screen, "overflow")),
			      "bounded work rejects overflow");
			check(p.stats().pending == 2 && p.stats().rejected == 1,
			      "overload counted");
			p.reset();
			p.submit(request(5, screen, "new session"));
			eventually([&] { return screen.count() == 1; });
			check(screen.shown[0].first == "new session",
			      "late response cannot repaint after reset");
			check(p.take_completed().size() == 1, "stale archive invalidated");
			const auto before = Pipeline::Clock::now();
			p.stop();
			check(Pipeline::Clock::now() - before < 500ms,
			      "owned workers join promptly");
			check(!p.submit(request(6, screen, "after stop")),
			      "stop prevents submission");
		}
		{
			Screen screen;
			std::atomic<bool> started{false}, release{false};
			Pipeline p;
			localvocal::CaptionOptions opts;
			opts.capacity = 2;
			p.configure(opts);
			auto sink = std::make_shared<RecordingAudit>();
			auto blocked = request(1, screen, "in-flight");
			blocked.final = false;
			blocked.translate = [&](auto cancelled, long) {
				started = true;
				while (!release && !cancelled->load())
					std::this_thread::sleep_for(1ms);
				return "in-flight";
			};
			check(p.submit(std::move(blocked)), "start in-flight work");
			eventually([&] { return started.load(); });
			check(p.submit(request(2, screen, "first final")), "queue first final");
			auto partial = request(3, screen, "stale partial");
			partial.final = false;
			add_audit(partial, sink, "compatible");
			check(p.submit(std::move(partial)), "fill queue with partial");
			auto replacement = request(4, screen, "new partial");
			replacement.final = false;
			add_audit(replacement, sink, "compatible");
			check(p.submit(std::move(replacement)), "full queue coalesces pending partial");
			check(sink->has("partial_superseded", 3), "superseded partial audit");
			check(p.submit(request(5, screen, "second final")), "final evicts pending partial");
			check(sink->has("partial_evicted_for_final", 4), "evicted partial audit");
			auto overflow_final = request(6, screen, "overflow final");
			add_audit(overflow_final, sink, "compatible");
			check(!p.submit(std::move(overflow_final)), "final-only full queue rejects final");
			auto overflow_partial = request(7, screen, "overflow partial");
			overflow_partial.final = false;
			check(!p.submit(std::move(overflow_partial)), "partial cannot evict finalized work");
			check(p.stats().pending == 2 && p.stats().rejected == 2 &&
			      p.stats().submitted == 5 && sink->has("submission_rejected", 6),
			      "queue bounds, submission and rejection statistics preserved");
			release = true;
			eventually([&] { return p.stats().translated == 3; });
			auto completed = p.take_completed();
			check(completed.size() == 2 && completed[0].context == 2 &&
			      completed[1].context == 5 && completed[0].sequence == 2 &&
			      completed[1].sequence == 5, "surviving finals translate and archive in order");
			check(!sink->has("translation_started", 3) &&
			      !sink->has("translation_started", 4), "evicted partials never translate");
		}
		{
			Screen screen;
			Pipeline p;
			o.max_age = 30ms;
			p.configure(o);
			std::atomic<bool> started{false}, release{false};
			auto old = request(1, screen, "old");
			old.translate = [&](auto cancelled, long) {
				started = true;
				while (!release && !cancelled->load())
					std::this_thread::sleep_for(1ms);
				return "old";
			};
			p.submit(std::move(old));
			eventually([&] { return started.load(); });
			p.submit(request(2, screen, "queued old"));
			std::this_thread::sleep_for(40ms);
			release = true;
			eventually([&] { return p.stats().expired == 2; });
			check(screen.count() == 0, "expired display suppressed");
			check(p.take_completed().size() == 1,
			      "successful full translation survives display expiry");
			p.submit(request(3, screen, "fresh"));
			eventually([&] { return screen.count() == 1; });
			check(screen.shown[0].first == "fresh", "progress after expired head");
		}
		{
			Screen screen;
			Pipeline p;
			localvocal::CaptionOptions options;
			options.readable = true;
			options.min_dwell = 1500ms;
			options.max_dwell = 1500ms;
			p.configure(options);
			auto sink = std::make_shared<RecordingAudit>();
			auto a = request(1, screen, "visible");
			add_audit(a, sink, "compatible");
			check(p.submit(std::move(a)), "submit audited compatible caption");
			eventually([&] { return sink->has("page_source_updated", 1); });
			p.reset();
			eventually([&] { return sink->has("page_dwell_cancelled", 1); });
			check(!sink->has("translation_failed", 1) && p.stats().expired == 0,
			      "intentional cancellation is neither translation failure nor expiry");
			auto failed = request(2, screen, "failure");
			add_audit(failed, sink, "google");
			failed.translate = [](auto, long) { return std::string{}; };
			check(p.submit(std::move(failed)), "submit audited failed translation");
			eventually([&] { return sink->has("translation_failed", 2); });
			check(!sink->has("page_source_updated", 2), "failed translation never publishes");
			check(sink->lost == 0, "provider-neutral lifecycle audit");
		}
		std::cout << checks << " caption/backend/cache/worker checks passed\n";
		return 0;
	} catch (const std::exception &e) {
		std::cerr << "FAILED: " << e.what() << '\n';
		return 1;
	}
}
