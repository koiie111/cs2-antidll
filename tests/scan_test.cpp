#include "scan.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace antidll;

struct Listener
{
	const char* match = "";
	const char* second = "";
};

struct Players
{
	std::array<bool, SlotCount> fake;
	std::array<std::uint64_t, SlotCount> ids{};
	std::array<Listener*, SlotCount> listeners{};

	Players() { fake.fill(true); }
	bool IsFakeClient(int slot) const { return fake[slot]; }
	std::uint64_t GetSteamID64(int slot) const { return ids[slot]; }
	Listener* GetLegacyGameEventListener(int slot) const { return listeners[slot]; }
};

struct Manager
{
	int checks = 0;
	[[gnu::noinline]] bool FindListener(Listener* listener, const char* event)
	{
		++checks;
		return std::strcmp(listener->match, event) == 0 || std::strcmp(listener->second, event) == 0;
	}
};

struct Utils
{
	Manager* manager = nullptr;
	int queries = 0;
	[[gnu::noinline]] Manager* GetGameEventManager()
	{
		++queries;
		return manager;
	}
};

void TestScan()
{
	Players players;
	Manager manager;
	Utils utils{&manager};
	PunishedSlots punished{};
	const std::vector<std::string> events{"first", "middle", "last"};
	Listener listener{"first", "last"};
	int detections = 0;
	int userId = 1;
	std::string match;
	const auto run = [&] {
		ScanSlots(players, utils, events, punished, 0, SlotCount, [&](int) { return userId; },
			[&](int slot, std::uint64_t id, const std::string& event) {
				assert(punished.at(slot).steamId == id);
				++detections;
				match = event;
			});
	};
	run();
	assert(utils.queries == 0 && manager.checks == 0);
	players.fake[0] = players.fake[63] = false;
	players.listeners[0] = &listener;
	run();
	assert(utils.queries == 0 && detections == 0);
	players.ids[0] = 100;
	players.ids[63] = 101;
	utils.manager = nullptr;
	run();
	assert(utils.queries == 1 && punished[0].steamId == 0 && detections == 0);
	utils.manager = &manager;
	run();
	assert(utils.queries == 2 && manager.checks == 1 && detections == 1 && match == "first");
	run();
	assert(utils.queries == 2 && detections == 1);
	players.ids[0] = 102;
	listener.match = "";
	run();
	assert(manager.checks == 4 && detections == 2 && match == "last");
	++userId; // The same SteamID reconnected with a new engine user ID.
	players.listeners[63] = &listener;
	listener.second = "";
	run();
	assert(utils.queries == 4 && manager.checks == 10 && detections == 2);
	listener.match = "middle";
	run();
	assert(utils.queries == 5 && manager.checks == 14 && detections == 4);

	// GameUtils reports empty slots as fake. Engine user IDs can be reused.
	players.fake[0] = true;
	players.ids[63] = 0;
	run();
	assert(punished[0].steamId == 0 && punished[63].steamId == 0);
	players.fake[0] = false;
	players.ids[63] = 101;
	run();
	assert(detections == 6);
	run();
	assert(detections == 6);

	// A replacement occupant may never match an event.
	players.ids[0] = 103;
	players.listeners[0] = nullptr;
	run();
	assert(punished[0].steamId == 0 && detections == 6);
}

void TestPunishment()
{
	struct Engine
	{
		std::vector<std::string> calls;
		void ServerCommand(const char* command) { calls.emplace_back(command); }
		void DisconnectClient(int slot, int reason)
		{
			assert(slot == 0 && reason == 7);
			calls.emplace_back("disconnect");
		}
	};

	// A loading client in slot 0 with user ID 256 has no SimpleAdmin target yet.
	for (const auto* command : {"css_addban {steamid} 0 AntiDLL",
		"css_addban {steamid} 0 AntiDLL; css_kick #{userid} Banned"})
	{
		Engine engine;
		Players players;
		players.fake[0] = false;
		players.ids[0] = 76561198000000001ULL;
		Listener listener{"bullet_impact"};
		players.listeners[0] = &listener;
		Manager manager;
		Utils utils{&manager};
		PunishedSlots punished{};
		for (int scan = 0; scan < 2; ++scan)
		{
			ScanSlots(players, utils, {"bullet_impact"}, punished, 0, SlotCount, [](int) { return 256; },
				[&](int slot, std::uint64_t id, const std::string&) {
					ApplyPunishment(engine, slot, 7, command, "player", std::to_string(id), std::to_string(slot));
				});
		}
		assert((engine.calls == std::vector<std::string>{"css_addban 76561198000000001 0 AntiDLL", "disconnect"}));
	}

	Engine kick;
	ApplyPunishment(kick, 0, 7, "", "", "", "");
	assert((kick.calls == std::vector<std::string>{"disconnect"}));

	Engine custom;
	ApplyPunishment(custom, 0, 7, "notify {steamid}", "", "123", "");
	assert((custom.calls == std::vector<std::string>{"notify 123"}));
}

void TestConfig()
{
	std::vector<std::string> events;
	std::istringstream input("\xEF\xBB\xBF" "one\r\n\r\ntwo\none\r\nlast");
	assert(ReadEvents(input, events));
	assert((events == std::vector<std::string>{"one", "two", "last"}));
	std::istringstream empty("\r\n\n");
	assert(!ReadEvents(empty, events) && events.size() == 3);
	std::istringstream whitespace(" \t\r\n   \n");
	assert(!ReadEvents(whitespace, events) && events.size() == 3);
	std::istringstream padded(" one\t\r\n\t \r\none\ntwo  ");
	assert(ReadEvents(padded, events));
	assert((events == std::vector<std::string>{"one", "two"}));
	std::istringstream error("event");
	error.setstate(std::ios_base::badbit);
	assert(!ReadEvents(error, events));

	float interval = 0;
	assert(ParseInterval(" 0.125 ", interval) && interval == 0.125f);
	for (const char* invalid : {"", "0", "-1", "nan", "inf", "1e90", "5seconds", "0.5.0"})
		assert(!ParseInterval(invalid, interval) && interval == 0.125f);
	assert(FormatTemplate("{name}: 100% {userid}/{userid} {unknown}", "{steamid}", "22", "0")
		== "22: 100% 0/0 {unknown}");
}

void TestClock()
{
	for (const double interval : {0.13, 1.0, 5.0, 10.0})
	{
		ScanClock clock;
		int scans = 0;
		double deadline = 0;
		for (int tick = 0; tick <= 3600 * 64; ++tick)
		{
			const double now = tick / 64.0;
			if (now + 1e-8 >= deadline)
			{
				const double error = now - scans * interval;
				assert(error >= -1e-8 && error <= (1.0 / 64) + 1e-8);
				++scans;
				deadline = now + clock.NextDelay(now, interval);
			}
		}
		assert(scans >= std::floor(3600.0 / interval) - 1);
		assert(clock.NextDelay(7200, interval) > 0);
		assert(clock.NextDelay(0, interval) == static_cast<float>(interval));
	}
}

// Mirrors the original no-match scan so only AntiDLL-side work is compared.
[[gnu::noinline]] void ScanOriginal(Players& players, Utils& utils, const std::vector<std::string>& events)
{
	for (int slot = 0; slot < SlotCount; ++slot)
	{
		if (players.IsFakeClient(slot) || !players.GetSteamID64(slot))
			continue;
		auto* listener = players.GetLegacyGameEventListener(slot);
		if (!listener)
			continue;
		for (const auto& event : events)
		{
			if (utils.GetGameEventManager()->FindListener(listener, event.c_str()))
				break;
		}
	}
}

void Benchmark(const std::vector<std::string>& events, int count, int groups, int series, bool spread)
{
	Players players;
	Listener listener;
	for (int i = 0; i < count; ++i)
	{
		const int slot = spread ? (i * 17) % SlotCount : i;
		players.fake[slot] = false;
		players.ids[slot] = static_cast<std::uint64_t>(i + 1);
		players.listeners[slot] = &listener;
	}
	PunishedSlots punished{};
	Manager manager;
	Utils utils{&manager};

	constexpr int SampleCount = 100;
	constexpr int Repeats = 150;
	const int width = SlotCount / std::max(groups, 1);
	std::vector<double> samples;
	samples.reserve(SampleCount * std::max(groups, 1));
	using Clock = std::chrono::steady_clock;
	for (int sample = -4; sample < SampleCount; ++sample)
	{
		for (int slot = 0; slot < SlotCount; slot += width)
		{
			const auto before = Clock::now();
			for (int rep = 0; rep < Repeats; ++rep)
			{
				if (!groups)
					ScanOriginal(players, utils, events);
				else
					ScanSlots(players, utils, events, punished, slot, slot + width, [](int) { return 1; },
						[](int, std::uint64_t, const std::string&) { std::abort(); });
			}
			const double ns = std::chrono::duration<double, std::nano>(Clock::now() - before).count() / Repeats;
			if (sample >= 0)
				samples.push_back(ns);
		}
	}
	assert(manager.checks == count * static_cast<int>(events.size()) * Repeats * (SampleCount + 4));
	std::sort(samples.begin(), samples.end());
	double sum = 0;
	for (const double value : samples)
		sum += value;
	const auto p = [&samples](double quantile) { return samples[static_cast<size_t>(quantile * (samples.size() - 1))]; };
	const int cycles = Repeats * (SampleCount + 4);
	std::cout << events.size() << ',' << count << ',' << spread << ',' << groups << ',' << series << ','
		<< sum / SampleCount << ',' << p(0.5) << ',' << p(0.95) << ',' << p(0.99) << ',' << samples.back()
		<< ',' << utils.queries / cycles << ',' << manager.checks / cycles << '\n';
}

int main(int argc, char** argv)
{
	for (int repeat = 0; repeat < 20; ++repeat)
	{
		TestScan();
		TestPunishment();
		TestConfig();
		TestClock();
	}
	if (argc == 1)
	{
		std::cout << "Scan, slot lifecycle, config, templates and deadlines passed\n";
		return 0;
	}

	std::cout << "events,players,spread,groups,series,cycle_ns,median_batch_ns,p95_batch_ns,p99_batch_ns,max_batch_ns,manager_calls,event_checks\n";
	for (int file = 1; file < argc; ++file)
	{
		std::ifstream input(argv[file]);
		std::vector<std::string> events;
		if (!ReadEvents(input, events))
			return 1;
		for (int count : {0, 1, 8, 16, 24, 32, 48, 64})
			for (bool spread : {false, true})
				for (int series = 0; series < 5; ++series)
				{
					constexpr int candidates[] = {0, 1, 4, 8, 16, 32, 64};
					for (int offset = 0; offset < 7; ++offset)
						Benchmark(events, count, candidates[(offset + series) % 7], series, spread);
				}
	}
}
