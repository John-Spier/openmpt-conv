#pragma once
// Furnace engine set up for offline use. Include only from translation units
// that use Furnace headers and no OpenMPT headers.
#include "engine/engine.h"
#include "ta-log.h"

#include <memory>
#include <stdexcept>
#include <string>

namespace conv
{
struct EngineHost
{
	DivEngine e;
	bool initialized = false;
	EngineHost()
	{
		logLevel = LOGLEVEL_ERROR;
		// load() registers the chip definitions without reading Furnace's
		// user configuration. This probe is not a module and is rejected.
		auto *probe = new unsigned char[64]{};
		e.load(probe, 64, "probe");
		e.setAudio(DIV_AUDIO_DUMMY);
	}
	void Init()
	{
		e.init();
		initialized = true;
	}
	// Load module data; Furnace takes ownership of a copy.
	void Load(const std::string &data, const std::string &nameHint)
	{
		auto *buf = new unsigned char[data.size()];
		std::copy(data.begin(), data.end(), buf);
		if(!e.load(buf, data.size(), nameHint.c_str()))
			throw std::runtime_error("Furnace could not load the module: " + e.getLastError());
	}
	~EngineHost()
	{
		if(initialized) e.quit(false);
	}
};
}  // namespace conv
