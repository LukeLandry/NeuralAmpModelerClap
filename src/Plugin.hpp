#pragma once

#include <clap/plugin.h>

namespace nam_clap
{
const clap_plugin_descriptor_t* descriptor();
const clap_plugin_t* create_plugin(const clap_host_t* host);
} // namespace nam_clap
