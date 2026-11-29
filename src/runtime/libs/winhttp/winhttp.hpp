#pragma once
#include "core/target.hpp"
#include <guiddef.h>

namespace xv::runtime {
class Registry;
namespace modules {
NetworkMode effective_network_mode();
void install_network(Registry &registry);
bool wrap_xml_http_request(const GUID &class_id, const GUID &iid, void **object);
} // namespace modules
} // namespace xv::runtime
