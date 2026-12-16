#pragma once

#include <map>
#include <string>
#include <string_view>

class ToolRegistry;
class Agent;

// Called only between turns by the cockpit worker.
std::string manageMcp(Agent &agent, std::string_view command);

void registerMcpTools(ToolRegistry &registry,
                      const std::map<std::string, std::string> &servers);
