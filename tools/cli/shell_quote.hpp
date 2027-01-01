#pragma once

#include <filesystem>
#include <string>

std::string shell_quote(const std::string& s);
std::string shell_quote(const std::filesystem::path& p);

// `cmd` as popen has to receive it so that the shell runs it as written.
std::string shell_command_line(const std::string& cmd);
