#include <clap/entry.h>
#include <clap/factory/plugin-factory.h>

#include <cstring>

#include "Plugin.hpp"

namespace
{
bool CLAP_ABI init(const char*)
{
  return true;
}

void CLAP_ABI deinit()
{
}

uint32_t CLAP_ABI get_plugin_count(const clap_plugin_factory_t*)
{
  return 1;
}

const clap_plugin_descriptor_t* CLAP_ABI get_plugin_descriptor(const clap_plugin_factory_t*, uint32_t index)
{
  return index == 0 ? nam_clap::descriptor() : nullptr;
}

const clap_plugin_t* CLAP_ABI create_plugin(const clap_plugin_factory_t*, const clap_host_t* host,
                                            const char* plugin_id)
{
  if (!host || !plugin_id || !clap_version_is_compatible(host->clap_version)
      || std::strcmp(plugin_id, nam_clap::descriptor()->id) != 0)
    return nullptr;
  return nam_clap::create_plugin(host);
}

const clap_plugin_factory_t factory = {
  get_plugin_count,
  get_plugin_descriptor,
  create_plugin,
};

const void* CLAP_ABI get_factory(const char* factory_id)
{
  if (factory_id && std::strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0)
    return &factory;
  return nullptr;
}
} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
  CLAP_VERSION_INIT,
  init,
  deinit,
  get_factory,
};
