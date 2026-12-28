#pragma once

#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <istream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace antidll
{
constexpr int SlotCount = 64;
struct PunishedConnection
{
	std::uint64_t steamId = 0;
	int userId = -1;
};
using PunishedSlots = std::array<PunishedConnection, SlotCount>;

inline bool ReadEvents(std::istream& input, std::vector<std::string>& events)
{
	std::vector<std::string> loaded;
	std::unordered_set<std::string> seen;
	bool first = true;
	for (std::string line; std::getline(input, line);)
	{
		if (first && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
			line.erase(0, 3);
		first = false;
		const auto start = line.find_first_not_of(" \t\r");
		if (start == std::string::npos)
			continue;
		line.erase(line.find_last_not_of(" \t\r") + 1);
		line.erase(0, start);
		if (seen.insert(line).second)
			loaded.push_back(std::move(line));
	}
	if (!input.eof() || input.bad() || loaded.empty())
		return false;
	events = std::move(loaded);
	return true;
}

inline bool ParseInterval(const char* text, float& interval)
{
	char* end;
	errno = 0;
	const float value = std::strtof(text, &end);
	if (end == text || errno == ERANGE || !std::isfinite(value) || value <= 0.0f)
		return false;
	end += std::strspn(end, " \t\r\n");
	if (*end)
		return false;
	interval = value;
	return true;
}

inline void ReplaceAll(std::string& text, std::string_view token, std::string_view value)
{
	size_t position = 0;
	while ((position = text.find(token, position)) != std::string::npos)
	{
		text.replace(position, token.size(), value);
		position += value.size();
	}
}

inline std::string FormatTemplate(std::string text, std::string_view name,
	std::string_view steamId, std::string_view slot)
{
	ReplaceAll(text, "{name}", name);
	ReplaceAll(text, "{steamid}", steamId);
	ReplaceAll(text, "{userid}", slot);
	return text;
}

inline bool MatchesCommand(std::string_view text, std::string_view action, std::string_view target)
{
	std::istringstream tokens{std::string(text)};
	std::string verb, argument;
	return (tokens >> verb >> argument) && verb == action && argument == target;
}

// SimpleAdmin can treat a loading client as offline. Queue the ban by SteamID
// and disconnect the detected slot while it still belongs to this connection.
template <typename Engine, typename Slot, typename Reason>
void ApplyPunishment(Engine& engine, Slot slot, Reason reason, std::string_view command,
	std::string_view name, std::string_view steamId, std::string_view user)
{
	if (!command.empty())
	{
		const auto separator = command.find(';');
		const auto first = command.substr(0, separator);
		const bool steamBan = MatchesCommand(first, "css_addban", "{steamid}");
		if (steamBan && separator != std::string_view::npos)
		{
			// Older settings queue a second kick by slot, which can target another client.
			const auto tail = command.substr(separator + 1);
			if (tail.find(';') == std::string_view::npos && MatchesCommand(tail, "css_kick", "#{userid}"))
				command = first;
		}
		const auto message = FormatTemplate(std::string(command), name, steamId, user);
		engine.ServerCommand(message.c_str());
		if (!steamBan)
			return;
	}
	engine.DisconnectClient(slot, reason);
}

// The manager and the listener are borrowed for this call only.
template <typename Players, typename Utils, typename UserId, typename Detection>
void ScanSlots(Players& players, Utils& utils, const std::vector<std::string>& events,
	PunishedSlots& punished, int first, int end, UserId&& getUserId, Detection&& onDetection)
{
	decltype(utils.GetGameEventManager()) manager = nullptr;
	for (int slot = first; slot < end; ++slot)
	{
		const auto steamId = players.IsFakeClient(slot) ? 0 : players.GetSteamID64(slot);
		auto& previous = punished[slot];
		if (previous.steamId)
		{
			if (previous.steamId == steamId && previous.userId == getUserId(slot))
				continue;
			previous = {};
		}
		if (!steamId)
			continue;
		auto* listener = players.GetLegacyGameEventListener(slot);
		if (!listener)
			continue;
		if (!manager)
		{
			manager = utils.GetGameEventManager();
			if (!manager)
				return;
		}
		for (const auto& event : events)
		{
			if (manager->FindListener(listener, event.c_str()))
			{
				previous = {steamId, getUserId(slot)};
				onDetection(slot, steamId, event);
				break;
			}
		}
	}
}

// Absolute deadlines keep fractional intervals from drifting by a tick per scan.
class ScanClock
{
public:
	float NextDelay(double now, double interval)
	{
		if (now < lastTime)
			nextScan = now;
		lastTime = now;
		nextScan += interval;
		if (nextScan <= now)
			nextScan = now + interval;
		return static_cast<float>(nextScan - now);
	}

private:
	double lastTime = std::numeric_limits<double>::infinity();
	double nextScan = 0.0;
};
}
