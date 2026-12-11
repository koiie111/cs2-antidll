#include "antidll.h"

#include <engine2/ivengineserver2.h>
#include <entity2/globalvars_base.h>
#include <filesystem/ifilesystem.h>
#include <igameevents.h>
#include <mathlib/vector.h>
#include <tier0/keyvalues.h>
#include <variant.h>

#include "include/menus.h"
#include "include/scan.h"

#include <fstream>

AntiDLL g_AntiDLL;
PLUGIN_EXPOSE(AntiDLL, g_AntiDLL);

namespace
{
constexpr const char* SettingsPath = "addons/configs/AntiDLL/settings.ini";
constexpr const char* EventsPath = "addons/configs/AntiDLL/events.txt";

struct Config
{
	std::vector<std::string> events;
	std::string chatMessage;
	std::string punishCommand;
	int punishType = 0;
	bool logs = false;
	float interval = 5.0f;
};

IFileSystem* filesystem = nullptr;
IVEngineServer2* engine = nullptr;
CTimer* scanTimer = nullptr;
IUtilsApi* utils = nullptr;
IPlayersApi* players = nullptr;
PluginId utilsId = 0;
PluginId playersId = 0;
Config config;
antidll::PunishedSlots punished{};
antidll::ScanClock scanClock;

const char* ReadConfig(IFileSystem* filesystem, Config& settings)
{
	auto* values = new KeyValues("Config");
	KeyValues::AutoDelete cleanup(values);
	if (!values->LoadFromFile(filesystem, SettingsPath))
		return "Cannot read addons/configs/AntiDLL/settings.ini";

	settings.punishType = values->GetInt("punish_type", 0);
	settings.punishCommand = values->GetString("punish_command", "");
	settings.chatMessage = values->GetString("chat_message", "");
	settings.logs = values->GetBool("logs", false);
	if (settings.punishType && settings.punishCommand.find_first_not_of(" \t\r\n") == std::string::npos)
		return "punish_command must be set in command mode";
	if (const auto* interval = values->FindKey("interval"))
	{
		switch (interval->GetDataType())
		{
			case KeyValues::TYPE_INT:
			case KeyValues::TYPE_FLOAT:
				settings.interval = values->GetFloat("interval", 0.0f);
				if (std::isfinite(settings.interval) && settings.interval > 0.0f)
					break;
				return "interval must be a finite positive number in seconds";
			case KeyValues::TYPE_STRING:
				if (antidll::ParseInterval(values->GetString("interval", ""), settings.interval))
					break;
				return "interval must be a finite positive number in seconds";
			default:
				return "interval must be a finite positive number in seconds";
		}
	}

	std::string path = std::string(g_SMAPI->GetBaseDir()) + "/" + EventsPath;
	std::ifstream events(path);
	if (!antidll::ReadEvents(events, settings.events))
		return "Cannot read a nonempty addons/configs/AntiDLL/events.txt";
	return nullptr;
}

void HandleDetection(int slot, std::uint64_t steamId, const std::string& event)
{
	const std::string_view command = config.punishType ? config.punishCommand : std::string_view{};
	const std::string_view chat = config.chatMessage;
	const auto needs = [command, chat](std::string_view token) {
		return command.find(token) != std::string_view::npos || chat.find(token) != std::string_view::npos;
	};

	const char* rawName = config.logs || needs("{name}") ? players->GetPlayerName(slot) : nullptr;
	const std::string name = rawName ? rawName : "";
	// Keep the original substitution order, including tokens introduced by the name.
	const auto hasValue = [&needs, &name](std::string_view token) {
		return needs(token) || name.find(token) != std::string::npos;
	};
	const std::string steam = config.logs || hasValue("{steamid}") ? std::to_string(steamId) : "";
	const std::string user = hasValue("{userid}") ? std::to_string(slot) : "";

	if (config.logs)
		utils->LogToFile("AntiDLL", "Player %s(%s) is using event %s\n", name.c_str(), steam.c_str(), event.c_str());
	if (!chat.empty())
	{
		const auto message = antidll::FormatTemplate(config.chatMessage, name, steam, user);
		utils->PrintToChatAll("%s", message.c_str());
	}
	if (config.punishType)
	{
		const auto message = antidll::FormatTemplate(config.punishCommand, name, steam, user);
		engine->ServerCommand(message.c_str());
	}
	else
	{
		engine->DisconnectClient(CPlayerSlot(slot), NETWORK_DISCONNECT_KICKED);
	}
}

float ScanPlayers()
{
	antidll::ScanSlots(*players, *utils, config.events, punished, 0, antidll::SlotCount,
		[](int slot) { return engine->GetPlayerUserId(CPlayerSlot(slot)).Get(); }, HandleDetection);

	if (const auto* globals = utils->GetCGlobalVars())
		return scanClock.NextDelay(globals->curtime, config.interval);
	scanClock = {};
	return config.interval;
}

void Stop()
{
	// OnPluginUnload can invalidate the timer provider before this runs.
	if (scanTimer && utils)
		utils->RemoveTimer(scanTimer);
	scanTimer = nullptr;
	utils = nullptr;
	players = nullptr;
	utilsId = playersId = 0;
	punished.fill({});
	scanClock = {};
}
}

bool AntiDLL::Load(PluginId id, ISmmAPI* ismm, char* error, size_t maxlen, bool)
{
	PLUGIN_SAVEVARS();

	GET_V_IFACE_CURRENT(GetFileSystemFactory, filesystem, IFileSystem, FILESYSTEM_INTERFACE_VERSION);
	GET_V_IFACE_CURRENT(GetEngineFactory, engine, IVEngineServer2, SOURCE2ENGINETOSERVER_INTERFACE_VERSION);

	ismm->AddListener(this, this);
	return true;
}

void AntiDLL::AllPluginsLoaded()
{
	if (scanTimer)
		return;

	int utilsStatus = META_IFACE_FAILED;
	int playersStatus = META_IFACE_FAILED;
	utils = static_cast<IUtilsApi*>(g_SMAPI->MetaFactory(Utils_INTERFACE, &utilsStatus, &utilsId));
	players = static_cast<IPlayersApi*>(g_SMAPI->MetaFactory(PLAYERS_INTERFACE, &playersStatus, &playersId));
	if (!utils || utilsStatus != META_IFACE_OK || !players || playersStatus != META_IFACE_OK)
	{
		Stop();
		META_CONPRINTF("[%s] GameUtils IUtilsApi and IPlayersApi are required. Checks disabled.\n", GetLogTag());
		return;
	}

	// The engine's KeyValues system is initialized by this stage on cold starts.
	Config settings;
	if (const auto* failure = ReadConfig(filesystem, settings))
	{
		Stop();
		META_CONPRINTF("[%s] %s. Checks disabled.\n", GetLogTag(), failure);
		return;
	}
	config = std::move(settings);

	scanTimer = utils->CreateTimer(config.interval, ScanPlayers);
}

void AntiDLL::OnPluginUnload(PluginId id)
{
	if (scanTimer && (id == utilsId || id == playersId))
	{
		if (id == utilsId)
			utils = nullptr;
		Stop();
		META_CONPRINTF("[%s] GameUtils unloaded. Reload AntiDLL after restoring GameUtils.\n", GetLogTag());
	}
}

bool AntiDLL::Unload(char*, size_t)
{
	Stop();
	config = {};
	return true;
}
///////////////////////////////////////
const char* AntiDLL::GetLicense()
{
	return "GPL";
}

const char* AntiDLL::GetVersion()
{
	return "1.0.3";
}

const char* AntiDLL::GetDate()
{
	return __DATE__;
}

const char *AntiDLL::GetLogTag()
{
	return "AntiDLL";
}

const char* AntiDLL::GetAuthor()
{
	return "Pisex";
}

const char* AntiDLL::GetDescription()
{
	return "AntiDLL";
}

const char* AntiDLL::GetName()
{
	return "AntiDLL";
}

const char* AntiDLL::GetURL()
{
	return "https://discord.gg/g798xERK5Y";
}
