#pragma once

#include <string>

namespace Slic3r { namespace Automation {

std::string load_or_create_token(const std::string& data_dir, std::string& err);
std::string regenerate_token(const std::string& data_dir, std::string& err);
std::string read_token_file(const std::string& token_path);
bool        constant_time_equals(const std::string& a, const std::string& b);

}} // namespace Slic3r::Automation
