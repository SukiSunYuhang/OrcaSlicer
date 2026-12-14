#pragma once

#include <cstddef>
#include <string>
#include <vector>

class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

struct CapturedScreenshot
{
    int         width  = 0;
    int         height = 0;
    std::size_t bytes  = 0;
    std::string png_base64;
    std::string raw_png;
};

bool capture_window_png(wxWindow* win, int max_dim, CapturedScreenshot& out, std::string& error_out);

bool capture_window_image(wxWindow* win, int max_dim, wxImage& out_img, std::string& error_out);

bool encode_image_jpeg(const class wxImage& img, std::string& out_jpeg, int quality = 85);

#ifdef _WIN32
bool capture_window_win32(wxWindow* win, wxImage& out, std::string& err);
#endif

bool save_png_bytes(const std::string& path, const std::string& raw_png, bool overwrite, std::string& error_out);

}}} // namespace Slic3r::GUI::Mcp
