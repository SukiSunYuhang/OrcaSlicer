#include "ScreenCapture.hpp"

#include "slic3r/GUI/GUI.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/convert.hpp>
#include <wx/base64.h>
#include <wx/bitmap.h>
#include <wx/dcclient.h>
#include <wx/dcmemory.h>
#include <wx/image.h>
#include <wx/mstream.h>
#include <wx/window.h>

#include <algorithm>
#include <fstream>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

boost::filesystem::path cap_path_from_u8(const std::string& p)
{
#ifdef _WIN32
    return boost::filesystem::path(boost::nowide::widen(p));
#else
    return boost::filesystem::path(p);
#endif
}

} // namespace

bool capture_window_image(wxWindow* win, int max_dim, wxImage& out_img, std::string& error_out)
{
    if (win == nullptr) {
        error_out = "Target window is null";
        return false;
    }

    const wxSize sz = win->GetSize();
    if (sz.x <= 0 || sz.y <= 0) {
        error_out = "Target window has zero size";
        return false;
    }

    if (!wxImage::FindHandler(wxBITMAP_TYPE_PNG))
        wxImage::AddHandler(new wxPNGHandler());
    if (!wxImage::FindHandler(wxBITMAP_TYPE_JPEG))
        wxImage::AddHandler(new wxJPEGHandler());

    wxImage img;
    bool    captured = false;
#ifdef _WIN32
    captured = capture_window_win32(win, img, error_out);
#endif
    if (!captured) {
        wxBitmap bmp(sz.x, sz.y, 24);
        {
            wxClientDC src_dc(win);
            wxMemoryDC mem_dc(bmp);
            captured = mem_dc.Blit(0, 0, sz.x, sz.y, &src_dc, 0, 0);
        }
        if (!captured || !bmp.IsOk()) {
            if (error_out.empty())
                error_out = "Failed to capture window bitmap";
            return false;
        }
        img = bmp.ConvertToImage();
        if (!img.IsOk()) {
            error_out = "Failed to convert captured bitmap to image";
            return false;
        }
    }

    if (max_dim > 0 && (img.GetWidth() > max_dim || img.GetHeight() > max_dim)) {
        const double scale = static_cast<double>(max_dim) / static_cast<double>(std::max(img.GetWidth(), img.GetHeight()));
        const int    nw    = std::max(1, static_cast<int>(img.GetWidth() * scale));
        const int    nh    = std::max(1, static_cast<int>(img.GetHeight() * scale));
        img.Rescale(nw, nh, wxIMAGE_QUALITY_BILINEAR);
    }

    out_img = std::move(img);
    return true;
}

bool capture_window_png(wxWindow* win, int max_dim, CapturedScreenshot& out, std::string& error_out)
{
    wxImage img;
    if (!capture_window_image(win, max_dim, img, error_out))
        return false;

    wxMemoryOutputStream stream;
    if (!img.SaveFile(stream, wxBITMAP_TYPE_PNG)) {
        error_out = "Failed to encode PNG screenshot";
        return false;
    }

    const wxStreamBuffer* buf = stream.GetOutputStreamBuffer();
    if (buf == nullptr || buf->GetBufferSize() == 0) {
        error_out = "Encoded PNG buffer is empty";
        return false;
    }

    out.width      = img.GetWidth();
    out.height     = img.GetHeight();
    out.bytes      = buf->GetBufferSize();
    out.raw_png.assign(static_cast<const char*>(buf->GetBufferStart()), out.bytes);
    out.png_base64 = wxBase64Encode(buf->GetBufferStart(), out.bytes).ToStdString();
    return true;
}

bool encode_image_jpeg(const wxImage& img, std::string& out_jpeg, int quality)
{
    if (!img.IsOk())
        return false;
    if (!wxImage::FindHandler(wxBITMAP_TYPE_JPEG))
        wxImage::AddHandler(new wxJPEGHandler());
    wxImage copy = img;
    copy.SetOption(wxIMAGE_OPTION_QUALITY, std::clamp(quality, 1, 100));
    wxMemoryOutputStream stream;
    if (!copy.SaveFile(stream, wxBITMAP_TYPE_JPEG))
        return false;
    const wxStreamBuffer* buf = stream.GetOutputStreamBuffer();
    if (buf == nullptr || buf->GetBufferSize() == 0)
        return false;
    out_jpeg.assign(static_cast<const char*>(buf->GetBufferStart()), buf->GetBufferSize());
    return true;
}

bool save_png_bytes(const std::string& path, const std::string& raw_png, bool overwrite, std::string& error_out)
{
    if (path.empty()) {
        error_out = "path cannot be empty";
        return false;
    }

    const boost::filesystem::path dst = cap_path_from_u8(path);
    boost::system::error_code     ec;
    if (!dst.parent_path().empty() && !boost::filesystem::exists(dst.parent_path(), ec)) {
        error_out = "Parent directory does not exist: " + dst.parent_path().string();
        return false;
    }
    if (boost::filesystem::exists(dst, ec) && !overwrite) {
        error_out = "Destination file already exists (pass overwrite=true to replace): " + path;
        return false;
    }

    std::ofstream ofs(dst.string(), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        error_out = "Failed to open destination file for writing: " + path;
        return false;
    }
    ofs.write(raw_png.data(), static_cast<std::streamsize>(raw_png.size()));
    if (!ofs.good()) {
        error_out = "Failed writing PNG data to " + path;
        return false;
    }
    return true;
}

}}} // namespace Slic3r::GUI::Mcp
