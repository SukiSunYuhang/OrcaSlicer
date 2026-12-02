#ifndef slic3r_GCode_PostProcessor_hpp_
#define slic3r_GCode_PostProcessor_hpp_

#include <string>

#include "../libslic3r.h"
#include "../PrintConfig.hpp"

namespace Slic3r {

class Print;

// Run post processing script / scripts if defined.
// Returns true if scripts or a selected slicing plugin required processing.
// Returns false if neither scripts nor slicing plugins are configured.
// A failure of the scripts or plugins, or of the file work around them, throws Slic3r::ExportError: it fails
// this export or upload, not the slice. A cancel, a fatal error and running out of memory keep their own
// exceptions.
// host is one of "File", "PrusaLink", "Repetier", "SL1Host", "OctoPrint", "FlashAir", "Duet", "AstroBox" ...
// If make_copy, then a temp file will be created for src_path by adding a ".pp" suffix and src_path will be updated.
// In that case the caller is responsible to delete the temp file created.
// output_name is the final name of the G-code on SD card or when uploaded to PrusaLink or OctoPrint.
// If uploading to PrusaLink or OctoPrint, then the file will be renamed to output_name first on the target host.
// The post-processing script may change the output_name.
extern bool run_post_process_scripts(std::string&              src_path,
                                     bool                      make_copy,
                                     const std::string&        host,
                                     std::string&              output_name,
                                     const DynamicPrintConfig& config,
                                     bool                      run_classic_scripts  = true,
                                     bool                      run_pipeline_plugins = true,
                                     const Print*              cancellation_source  = nullptr);

inline bool run_post_process_scripts(std::string &src_path, const DynamicPrintConfig &config)
{
	std::string src_path_name = src_path;
	return run_post_process_scripts(src_path, false, "File", src_path_name, config);
}

// BBS
extern void gcode_add_line_number(const std::string &path, const DynamicPrintConfig &config);

} // namespace Slic3r

#endif /* slic3r_GCode_PostProcessor_hpp_ */
