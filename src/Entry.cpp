#include <clap/entry.h>

namespace
{
bool CLAP_ABI init(const char*)
{
  return true;
}

void CLAP_ABI deinit()
{
}

const void* CLAP_ABI get_factory(const char*)
{
  return nullptr;
}
} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
  CLAP_VERSION_INIT,
  init,
  deinit,
  get_factory,
};
