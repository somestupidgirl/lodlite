#pragma once
// The game builds the SKSE plugin runs on (SKSEPluginInfo in main.cpp: 1.6.1170 and 1.7.104), and
// the few addresses that differ between them. Every other Address Library ID, call offset and struct
// offset the plugin uses is the same in both: read in IDA on 1.6.1170, and checked on 2026-12-18
// against the 1.7.104 executable and its Address Library (versionlib-1-7-104-0.bin, format 5).

namespace lodlite::engine {

// 1.7.x (1.7.104); else 1.6.1170.
inline bool IsRuntime17()
{
	return REL::Module::get().version() >= REL::Version(1, 7, 0, 0);
}

}
