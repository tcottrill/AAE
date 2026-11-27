#include "analog_cfg_block.h"
#include <cstring>

static bool dev_id_fits(const char* id)
{
	return memchr(id, 0, sizeof(((AnalogControlCfg*)0)->dev_id)) != 0;
}

void analog_cfg_encode(const AnalogCfgEntry* e, int count, std::vector<uint8_t>& out)
{
	std::vector<const AnalogCfgEntry*> keep;
	for (int i = 0; i < count && keep.size() < ANALOG_CFG_MAX_ENTRIES; i++)
		if (dev_id_fits(e[i].cfg.dev_id))
			keep.push_back(&e[i]);

	out.push_back('A'); out.push_back('A'); out.push_back('E'); out.push_back('X');
	out.push_back(ANALOG_CFG_VERSION);
	out.push_back(static_cast<uint8_t>(keep.size()));
	for (size_t i = 0; i < keep.size(); i++)
	{
		const AnalogCfgEntry& x = *keep[i];
		out.push_back(x.port);
		out.push_back(static_cast<uint8_t>(x.cfg.mode));
		out.push_back(x.cfg.kind);
		out.push_back(static_cast<uint8_t>(x.cfg.stick));
		out.push_back(static_cast<uint8_t>(x.cfg.axis));
		out.push_back(static_cast<uint8_t>(x.cfg.trigger));
		for (size_t k = 0; k < sizeof(x.cfg.dev_id); k++)
			out.push_back(static_cast<uint8_t>(x.cfg.dev_id[k]));
		out.push_back(x.cfg.centre_speed <= ANALOG_CFG_MAX_CENTRE_SPEED ? x.cfg.centre_speed : 0);
		out.push_back(x.cfg.dial_1to1 == 1 ? 1 : 0);
	}
}

bool analog_cfg_decode(const uint8_t* data, size_t size, std::vector<AnalogCfgEntry>& out)
{
	out.clear();
	if (!data || size < ANALOG_CFG_HEADER_SIZE)
		return false;
	if (memcmp(data, "AAEX", 4) != 0 || (data[4] != 1 && data[4] != 2 && data[4] != ANALOG_CFG_VERSION))
		return false;
	const bool v2 = data[4] >= 2;
	const bool v3 = data[4] >= 3;
	const size_t entry_size = v3 ? ANALOG_CFG_ENTRY_SIZE : (v2 ? ANALOG_CFG_ENTRY_SIZE_V2 : ANALOG_CFG_ENTRY_SIZE_V1);
	const size_t count = data[5];
	if (count > ANALOG_CFG_MAX_ENTRIES)
		return false;
	if (size < ANALOG_CFG_HEADER_SIZE + count * entry_size)
		return false;

	const uint8_t* p = data + ANALOG_CFG_HEADER_SIZE;
	for (size_t i = 0; i < count; i++, p += entry_size)
	{
		if (p[1] > 2 || p[2] > 2)
		{
			out.clear();
			return false;
		}
		AnalogCfgEntry x;
		x.port = p[0];
		x.cfg.mode = static_cast<AnalogMode>(p[1]);
		x.cfg.kind = p[2];
		x.cfg.stick = static_cast<int8_t>(p[3]);
		x.cfg.axis = static_cast<int8_t>(p[4]);
		x.cfg.trigger = static_cast<int8_t>(p[5]);
		memcpy(x.cfg.dev_id, p + 6, sizeof(x.cfg.dev_id));
		if (!dev_id_fits(x.cfg.dev_id))
		{
			out.clear();
			return false;
		}
		if (v2)
		{
			const uint8_t cs = p[ANALOG_CFG_ENTRY_SIZE_V1];
			x.cfg.centre_speed = cs <= ANALOG_CFG_MAX_CENTRE_SPEED ? cs : 0;
		}
		if (v3)
			x.cfg.dial_1to1 = p[ANALOG_CFG_ENTRY_SIZE_V2] == 1 ? 1 : 0;
		out.push_back(x);
	}
	return true;
}

bool analog_cfg_entry_valid(const AnalogCfgEntry& e, const bool* port_is_analog, int port_count)
{
	if (!port_is_analog || e.port >= port_count)
		return false;
	return port_is_analog[e.port];
}
