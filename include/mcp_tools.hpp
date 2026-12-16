#pragma once

#include <map>
#include <string>

class ToolRegistry;

void registerMcpTools(ToolRegistry &registry,
                      const std::map<std::string, std::string> &servers);
