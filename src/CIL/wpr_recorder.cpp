#include "wpr_recorder.h"
#include <windows.h>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <string>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <nlohmann/json.hpp>
#include "utils.h"

namespace cil {

// Minimum number of CSV columns required to parse a disk I/O row:
// 0: IO Type, 1: Start Time (us), 2: End Time (us), 3: IO Time (us),
// 4: Disk SrvT (us), 5: IO Size (bytes), 6: Byte Offset.
constexpr size_t kMinCsvColumns = 7;

// Static profile definition
const std::string WPRRecorder::kProfileDiskIO = "diskio";

// Constructor - Initialize  WPR recorder and set output directory
WPRRecorder::WPRRecorder()
    : is_recording_(false) {
  // Get the root directory using the utility function
  std::filesystem::path root_dir = utils::GetRootDirectory();
  
  // Set output directory to root_dir/wpr_traces
  output_directory_ = (root_dir / "wpr_traces").string();
}

// Destructor - Stop recording if in progress
WPRRecorder::~WPRRecorder() {
  if (is_recording_) {
    StopRecording();
  }
}

// Initialize WPR recorder and check if WPR is available
bool WPRRecorder::Initialize() {
  last_error_.clear();
  
  // Step 1: Check if WPR is present on the system
  STARTUPINFOA si = {sizeof(si)};
  PROCESS_INFORMATION pi;
  SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
  
  // Create pipes to capture command output
  HANDLE hReadPipe, hWritePipe;
  if (!CreatePipe(&hReadPipe, &hWritePipe, &sa, 0)) {
    std::ostringstream oss;
    oss << "Failed to create pipe: " << ::GetLastError();
    last_error_ = oss.str();
    std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }
  
  // Set the write handle to be inheritable
  SetHandleInformation(hReadPipe, HANDLE_FLAG_INHERIT, 0);
  
  si.hStdError = hWritePipe;
  si.hStdOutput = hWritePipe;
  si.dwFlags |= STARTF_USESTDHANDLES;
  
  // Execute wpr -status to check availability and current status
  char cmd[] = "wpr -status";
  
  if (!CreateProcessA(
      NULL,
      cmd,
      NULL, NULL, TRUE,
      CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    DWORD error = ::GetLastError();
    CloseHandle(hReadPipe);
    CloseHandle(hWritePipe);
    
    // Error 2 (ERROR_FILE_NOT_FOUND) means wpr.exe is not in PATH
    if (error == 2) {
      last_error_ = "WPR (wpr.exe) not found. Please install Windows Performance Toolkit.";
    } else {
      std::ostringstream oss;
      oss << "Failed to execute WPR: " << error;
      last_error_ = oss.str();
    }
    std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }
  
  // Wait for the process to complete
  DWORD wait_result = WaitForSingleObject(pi.hProcess, 5000);

  // If the wait timed out, the child is still alive and the pipe will never hit
  // EOF, so reading it below would block indefinitely. Terminate the process
  // and bail out before attempting to read the pipe.
  if (wait_result != WAIT_OBJECT_0) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 1000);

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hReadPipe);
    CloseHandle(hWritePipe);

    std::ostringstream oss;
    oss << "WPR status check timed out (wait_result: " << wait_result << ")";
    last_error_ = oss.str();
    std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Get the exit code
  DWORD exit_code;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  
  // IMPORTANT: Close the parent's copy of the write end BEFORE reading. The
  // child process inherits its own copy of hWritePipe; if the parent keeps its
  // copy open, ReadFile below never sees EOF and blocks forever (deadlock).
  CloseHandle(hWritePipe);
  
  // Read the captured output from the pipe. The exit code of `wpr -status` is
  // always 0 regardless of whether WPR is recording, so the recording state can
  // only be determined from the command's text output.
  std::string status_output;
  {
    char buffer[4096];
    DWORD bytes_read = 0;
    while (ReadFile(hReadPipe, buffer, sizeof(buffer) - 1, &bytes_read, NULL) &&
           bytes_read > 0) {
      buffer[bytes_read] = '\0';
      status_output += buffer;
    }
  }
  
  // Close handles
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(hReadPipe);
  
  // Step 2: Check WPR status based on exit code
  // Exit code > 1 = WPR check failed (wpr.exe could not report its status)
  if (exit_code > 1) {
    std::ostringstream oss;
    oss << "WPR check failed with exit code: " << exit_code;
    last_error_ = oss.str();
    return false;
  }
  
  // Step 3: Determine whether WPR is currently recording from the text output.
  // `wpr -status` prints "WPR recording is in progress..." when a session is
  // active and "WPR is not recording" otherwise. The exit code is 0 in both
  // cases, so we must inspect the captured output text.
  const bool is_recording =
      status_output.find("recording is in progress") != std::string::npos;
  
  if (is_recording) {
    // WPR is recording, stop it forcefully
    STARTUPINFOA si_stop = {sizeof(si_stop)};
    PROCESS_INFORMATION pi_stop;
    
    char cmd_stop[] = "wpr -cancel";
    
    if (!CreateProcessA(
        NULL,
        cmd_stop,
        NULL, NULL, FALSE,
        CREATE_NO_WINDOW, NULL, NULL, &si_stop, &pi_stop)) {
      std::ostringstream oss;
      oss << "Failed to stop WPR recording: " << ::GetLastError();
      last_error_ = oss.str();
      std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
      return false;
    }
    
    // Wait for the stop command to complete
    WaitForSingleObject(pi_stop.hProcess, 10000);  // Give more time for cancel
    
    // Get the exit code of the cancel command
    DWORD cancel_exit_code;
    GetExitCodeProcess(pi_stop.hProcess, &cancel_exit_code);
    
    CloseHandle(pi_stop.hProcess);
    CloseHandle(pi_stop.hThread);
    
    if (cancel_exit_code != 0) {
      std::ostringstream oss;
      oss << "Failed to cancel WPR recording with exit code: " << cancel_exit_code;
      last_error_ = oss.str();
      std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
      return false;
    }
  }
  
  // WPR is available and ready for fresh recording
  return true;
}

// Start WPR recording with specified profile and output file
bool WPRRecorder::StartRecording(const std::string& profile, const std::string& output_file) {
  if (is_recording_) {
    last_error_ = "Recording already in progress";
    std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Store the current profile
  current_profile_ = profile;

  // Generate output file path if not provided
  current_output_filename_ = output_file;
  if (current_output_filename_.empty()) {
    // Generate timestamp-based filename
    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);
    std::tm local_tm{};
    localtime_s(&local_tm, &time_t);  // Thread-safe local time conversion
    std::stringstream ss;
    ss << "wpr_trace_" << std::put_time(&local_tm,
                                        "%Y%m%d_%H%M%S") << ".etl";
    current_output_filename_ = ss.str();
  }

  // Build WPR start command
  std::stringstream cmd;
  cmd << "wpr -start " << profile;
  std::string cmd_str = cmd.str();

  // Execute WPR start command
  STARTUPINFOA si = {sizeof(si)};
  PROCESS_INFORMATION pi;
  
  if (!CreateProcessA(
      NULL,
      cmd_str.data(),
      NULL, NULL, FALSE,
      CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    std::ostringstream oss;
    oss << "Failed to start WPR: " << ::GetLastError();
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Wait for WPR to start
  DWORD wait_result = WaitForSingleObject(pi.hProcess, 5000);

  // Get the exit code to check if WPR started successfully
  DWORD exit_code;
  GetExitCodeProcess(pi.hProcess, &exit_code);

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  if (wait_result != WAIT_OBJECT_0) {
    std::ostringstream oss;
    oss << "WPR start command timed out (wait_result: " << wait_result << ")";
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  if (exit_code != 0) {
    std::ostringstream oss;
    oss << "WPR start command failed with exit code: " << exit_code;
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  is_recording_ = true;
  return true;
}

// Stop WPR recording and save trace to file
bool WPRRecorder::StopRecording() {
  if (!is_recording_) {
    last_error_ = "No recording in progress";
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Create output directory if it doesn't exist
  try {
    std::filesystem::create_directories(output_directory_);
  } catch (const std::filesystem::filesystem_error& e) {
    last_error_ = "Failed to create output directory: " + std::string(e.what());
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Build full output path
  std::filesystem::path full_path = std::filesystem::path(output_directory_) / current_output_filename_;

  // Build WPR stop command
  std::stringstream cmd;
  cmd << "wpr -stop \"" << full_path.string() << "\"";
  std::string cmd_str = cmd.str();

  // Execute WPR stop command
  STARTUPINFOA si = {sizeof(si)};
  PROCESS_INFORMATION pi;
  
  if (!CreateProcessA(
      NULL,
      cmd_str.data(),
      NULL, NULL, FALSE,
      CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    DWORD error = ::GetLastError();
    std::ostringstream oss;
    oss << "Failed to stop WPR: CreateProcess error " << error;
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    is_recording_ = false;
    return false;
  }

  // Wait for WPR to stop and save trace
  DWORD wait_result = WaitForSingleObject(pi.hProcess, 1800000);  // 30 minutes for large traces

  if (wait_result != WAIT_OBJECT_0) {
    std::ostringstream oss;
    oss << "WPR stop command timed out (wait_result: " << wait_result << ")";
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    is_recording_ = false;
    return false;
  }

  // Get the exit code (only valid after the process has exited)
  DWORD exit_code;
  GetExitCodeProcess(pi.hProcess, &exit_code);

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  if (exit_code != 0) {
    std::ostringstream oss;
    oss << "\nWPR stop command failed with exit code: " << exit_code;
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    is_recording_ = false;
    return false;
  }

  is_recording_ = false;

  // Check if the file was actually created
  if (!std::filesystem::exists(full_path)) {
    std::cerr << "\n[WPR] WARNING: Trace file was not created at expected location: " << full_path.string() << std::endl;
  }

  return true;
}

// Convert ETL file to CSV file via xperf
bool WPRRecorder::ConvertETLToCSV(const std::string& etl_file) {
  // Build full paths for ETL and CSV files. Accept either a bare filename
  // (joined with the output directory) or an already-absolute path.
  std::filesystem::path etl_path(etl_file);
  std::filesystem::path etl_full_path =
      etl_path.is_absolute() ? etl_path
                             : std::filesystem::path(output_directory_) / etl_path;
  std::filesystem::path csv_full_path = etl_full_path;
  csv_full_path.replace_extension(".csv");

  // Use xperf command-line tool to convert ETL to CSV with diskio details
  // Convert paths to use backslashes for Windows xperf
  std::string etl_path_str = etl_full_path.string();
  std::replace(etl_path_str.begin(), etl_path_str.end(), '/', '\\');

  std::string csv_path_str = csv_full_path.string();
  std::replace(csv_path_str.begin(), csv_path_str.end(), '/', '\\');

  std::stringstream cmd;
  cmd << "xperf -i \"" << etl_path_str << "\" -o \"" << csv_path_str << "\" -a diskio -detail";
  std::string cmd_str = cmd.str();

  STARTUPINFOA si = {sizeof(si)};
  PROCESS_INFORMATION pi;

  if (!CreateProcessA(
      NULL,
      cmd_str.data(),
      NULL, NULL, FALSE,
      CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    std::ostringstream oss;
    oss << "Failed to convert ETL to CSV (CreateProcessA): " << ::GetLastError();
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  DWORD wait_result = WaitForSingleObject(pi.hProcess, 600000);  // 5 minutes for large traces

  if (wait_result != WAIT_OBJECT_0) {
    std::ostringstream oss;
    oss << "xperf command timed out (wait_result: " << wait_result << ")";
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return false;
  }

  // Get the exit code (only valid after the process has exited)
  DWORD exit_code;
  GetExitCodeProcess(pi.hProcess, &exit_code);

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);

  if (exit_code != 0) {
    std::ostringstream oss;
    oss << "xperf command failed with exit code: " << exit_code << " (x64=0x" << std::hex << exit_code << std::dec << ")";
    last_error_ = oss.str();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    std::cerr << "[WPR] Common causes:" << std::endl;
    std::cerr << "[WPR]   - ETL file is corrupted or incomplete" << std::endl;
    std::cerr << "[WPR]   - ETL file is locked by another process" << std::endl;
    std::cerr << "[WPR]   - Insufficient permissions to read/write the file" << std::endl;
    std::cerr << "[WPR]   - Trace session is still active" << std::endl;
    return false;
  }

  // Check if CSV file was created
  if (!std::filesystem::exists(csv_full_path)) {
    last_error_ = "CSV file was not created: " + csv_full_path.string();
    std::cerr << "\n[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  return true;
}

// Returns true if the line is the CSV column-header row. xperf emits a
// metadata preamble (whose length varies by profile and tool version)
// before the actual column header, so consumers detect the header by its
// content rather than assuming a fixed position.
//
// The header layout is profile-specific. For the diskio profile the header
// contains "IO Type" and "Start Time". For other profiles (no layout known
// yet), fall back to treating the first non-empty line as the header; add a
// profile-specific pattern here when a new profile's CSV layout is defined.
bool WPRRecorder::IsCsvHeaderRow(const std::string& line) const {
  if (line.empty()) {
    return false;
  }

  if (current_profile_ == kProfileDiskIO) {
    return line.find("IO Type") != std::string::npos &&
           line.find("Start Time") != std::string::npos;
  }

  // Unknown profile layout: first non-empty line is the best guess.
  return true;
}

// Process filtering: check if process name matches include list (case-insensitive)
bool WPRRecorder::ShouldIncludeProcess(const std::string& process_name) const {
  if (!metrics_config_.enable_process_filtering) return true;

  return metrics_config_.MatchesProcessPattern(process_name);
}

// Create a filtered CSV containing only MLPerf-related process I/O rows.
// Returns true if the filtered file was written successfully (even if zero
// rows matched). Returns false only on file errors. If matched_rows_out is
// non-null, it receives the number of rows that matched the filter.
bool WPRRecorder::CreateFilteredCSV(const std::string& original_csv,
                                    const std::string& filtered_csv,
                                    int* matched_rows_out) {
  if (matched_rows_out != nullptr) {
    *matched_rows_out = 0;
  }
 
  std::ifstream in_file(original_csv);
  if (!in_file.is_open()) {
    last_error_ = "Failed to open original CSV: " + original_csv;
    return false;
  }

  std::ofstream out_file(filtered_csv);
  if (!out_file.is_open()) {
    last_error_ = "Failed to create filtered CSV: " + filtered_csv;
    return false;
  }

  std::string line;
  int kept_rows = 0;

  // Scan forward to the column-header row. xperf emits a metadata preamble
  // of variable length before the header, so detect it by content.
  bool header_found = false;
  while (std::getline(in_file, line)) {
    if (IsCsvHeaderRow(line)) {
      out_file << line << "\n";
      header_found = true;
      break;
    }
  }

  if (!header_found) {
    last_error_ = "Column header row not found in CSV: " + original_csv;
    std::cerr << "[WPR] ERROR: " << last_error_ << std::endl;
    return false;
  }

  // Process data rows
  while (std::getline(in_file, line)) {
    if (line.empty()) {
      continue;
    }

    // Parse CSV line respecting quoted fields. Process names may contain
    // commas (e.g. "C:\Program Files\app.exe, 1234"), so a naive split on ','
    // would misalign the columns. Extract column 13 (Process Name) honoring
    // double-quoted fields and escaped quotes ("").
    std::string process_name;
    {
      size_t pos = 0;
      int col = 0;
      while (col <= 13 && pos <= line.size()) {
        // Skip leading whitespace before the field.
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
          pos++;
        }

        std::string field;
        if (pos < line.size() && line[pos] == '"') {
          // Quoted field: consume until the closing quote, handling "" escapes.
          pos++;
          while (pos < line.size()) {
            if (line[pos] == '"') {
              if (pos + 1 < line.size() && line[pos + 1] == '"') {
                field += '"';  // escaped quote
                pos += 2;
              } else {
                pos++;  // closing quote
                break;
              }
            } else {
              field += line[pos];
              pos++;
            }
          }
        } else {
          // Unquoted field: consume until the next comma.
          while (pos < line.size() && line[pos] != ',') {
            field += line[pos];
            pos++;
          }
        }

        if (col == 13) {
          process_name = field;
        }

        // Advance past the field separator (if any).
        if (pos < line.size() && line[pos] == ',') {
          pos++;
        }
        col++;
      }
    }
    // Trim surrounding whitespace from the extracted process name.
    process_name.erase(0, process_name.find_first_not_of(" \t\r\n"));
    process_name.erase(process_name.find_last_not_of(" \t\r\n") + 1);

    // Check if process should be included
    if (ShouldIncludeProcess(process_name)) {
      out_file << line << "\n";
      kept_rows++;
    }
  }

  in_file.close();
  out_file.close();

  if (matched_rows_out != nullptr) {
    *matched_rows_out = kept_rows;
  }

  if (kept_rows == 0) {
    std::cerr << "[WPR] WARNING: No MLPerf process I/Os found in CSV!" << std::endl;
    std::cerr << "[WPR] Check process filter patterns in configuration." << std::endl;
  }

  // Return true because the filtered file was written successfully. The caller
  // can inspect matched_rows_out to distinguish "no matching rows" from a file
  // error (which returns false).
  return true;
}

// Format bytes in human-readable format (KB, MB, GB, TB)
std::string WPRRecorder::FormatBytes(double bytes) const {
  const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  int unit_index = 0;
  
  while (bytes >= 1024.0 && unit_index < 4) {
    bytes /= 1024.0;
    unit_index++;
  }
  
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << bytes << " " << units[unit_index];
  return oss.str();
}

// Calculate percentile using Type 7 (R-7) method
// Industry standard used by NumPy, R, and Excel PERCENTILE.INC
double WPRRecorder::CalculatePercentile(const std::vector<double>& values, double percentile) const {
  if (values.empty()) return 0.0;
  if (percentile < 0.0 || percentile > 1.0) return 0.0;
  
  std::vector<double> sorted = values;
  std::sort(sorted.begin(), sorted.end());
  
  size_t n = sorted.size();
  
  // A single value is its own percentile at any rank.
  if (n == 1) return sorted[0];
  
  // R-7 method: h = (n-1)*p + 1, then linear interpolation
  double h = (n - 1) * percentile + 1;
  size_t h_floor = static_cast<size_t>(std::floor(h)) - 1;
  size_t h_ceil = static_cast<size_t>(std::ceil(h)) - 1;
  double remainder = h - std::floor(h);
  
  // Boundary checks
  if (h_ceil >= n) h_ceil = n - 1;
  if (h_floor >= n) h_floor = n - 1;
  
  // Linear interpolation
  return sorted[h_floor] + remainder * (sorted[h_ceil] - sorted[h_floor]);
}

// Analyze I/O pattern (sequential vs random): an I/O is sequential if and
// only if its byte offset exactly matches the end of the previous I/O of the
// same type (current_offset == prev_offset + prev_size). No gap tolerance
// and no minimum run length are applied - this is a purely pairwise,
// back-to-back offset continuity check against the offsets in the CSV.
void WPRRecorder::AnalyzeIOPattern(DiskIOStats& stats) const {
  // sanity check
  if (stats.byte_offsets.size() != stats.io_types.size() ||
      stats.io_sizes.size() != stats.io_types.size()) {
    return;
  }

  size_t total_ios = stats.byte_offsets.size();

  double prev_offset = -1.0;
  double prev_size = 0.0;
  std::string prev_io_type = "";
  size_t sequential_ios = 0;

  for (size_t i = 0; i < total_ios; ++i) {
    double current_offset = stats.byte_offsets[i];
    std::string current_type = stats.io_types[i];

    // Sequential iff the current offset is exactly where the previous I/O
    // of the same type ended. The first I/O (or first after a type change)
    // has no predecessor and is therefore never sequential.
    if (prev_offset >= 0.0 && current_type == prev_io_type &&
        current_offset == prev_offset + prev_size) {
      sequential_ios++;
    }

    prev_offset = stats.byte_offsets[i];
    prev_size = stats.io_sizes[i];
    prev_io_type = current_type;
  }

  stats.strict_sequential_ios = sequential_ios;
  if (total_ios > 0) {
    stats.sequentiality_ratio = static_cast<double>(sequential_ios) / total_ios;
  }
}

// Classify I/O workload type using SPEC SFS methodology
void WPRRecorder::ClassifyIOWorkload(DiskIOStats& stats) const {
  // Calculate ratios
  double total_bytes = stats.read_bytes + stats.write_bytes;
  double total_operations = stats.read_operations + stats.write_operations;
  double total_time = stats.read_time_ms + stats.write_time_ms;
  
  if (stats.write_bytes > 0) {
    stats.read_write_ratio = stats.read_bytes / stats.write_bytes;
  }
  if (stats.write_operations > 0) {
    stats.read_operation_ratio = stats.read_operations / stats.write_operations;
  }
  if (stats.write_time_ms > 0) {
    stats.read_time_ratio = stats.read_time_ms / stats.write_time_ms;
  }
  
  // Industry standard: Use weighted classification based on multiple factors
  // Following SPEC SFS 2014 and TPC-C classification methodology
  
  double read_byte_score = (total_bytes > 0) ? (stats.read_bytes / total_bytes) : 0.5;
  double read_op_score = (total_operations > 0) ? (stats.read_operations / total_operations) : 0.5;
  double read_time_score = (total_time > 0) ? (stats.read_time_ms / total_time) : 0.5;
  
  // Weighted average (equal weights for simplicity, can be adjusted)
  double overall_read_score = (read_byte_score + read_op_score + read_time_score) / 3.0;
  
  // Convert the configured read/write ratios to read-fraction thresholds.
  // read_heavy_ratio (e.g. 3.0 = 3:1 read/write) maps to 3.0/(3.0+1) = 0.75,
  // and write_heavy_ratio (e.g. 0.33 = 1:3 read/write) maps to 0.33/(0.33+1).
  double read_heavy_threshold = metrics_config_.read_heavy_ratio / (metrics_config_.read_heavy_ratio + 1.0);
  double write_heavy_threshold = metrics_config_.write_heavy_ratio / (metrics_config_.write_heavy_ratio + 1.0);
  
  // Classification based on SPEC SFS thresholds (using config)
  if (overall_read_score >= read_heavy_threshold) {
    stats.io_workload_type = "read_heavy";
  } else if (overall_read_score <= write_heavy_threshold) {
    stats.io_workload_type = "write_heavy";
  } else if (std::abs(overall_read_score - 0.5) <= metrics_config_.balanced_tolerance) {
    stats.io_workload_type = "balanced";
  } else {
    stats.io_workload_type = "mixed";
  }
}

// Maps an I/O to a stage
std::string WPRRecorder::FindStageForIO(
    double start_time_us,
    const std::map<std::string, std::pair<uint64_t, uint64_t>>& stage_timestamps) const {
  for (const auto& [stage_name, times] : stage_timestamps) {
    uint64_t stage_start_us = times.first;
    uint64_t stage_end_us = times.second;

    // Skip stages with invalid boundaries
    if (stage_start_us == 0 || stage_end_us == 0 || stage_start_us >= stage_end_us) {
      continue;
    }

    if (start_time_us >= stage_start_us && start_time_us < stage_end_us) {
      return stage_name;
    }
  }
  return "";
}

// Calculate throughput and IOPS metrics (wall clock and effective)
void WPRRecorder::CalculateThroughput(DiskIOStats& stats) const {
  if (stats.start_times.empty() || stats.end_times.empty()) {
    return;
  }

  double elapsed_time_ms = stats.end_times.back() - stats.start_times.front();
  double read_time_sec = stats.read_time_ms / 1000.0;
  double write_time_sec = stats.write_time_ms / 1000.0;
  double total_io_time_sec = read_time_sec + write_time_sec;

  // Wall clock based throughput
  if (elapsed_time_ms > 0) {
    double elapsed_time_sec = elapsed_time_ms / 1000.0;
    stats.wall_clock_read_throughput = stats.read_bytes / elapsed_time_sec;
    stats.wall_clock_write_throughput = stats.write_bytes / elapsed_time_sec;
    stats.wall_clock_total_iops = (stats.read_operations + stats.write_operations) / elapsed_time_sec;
    stats.wall_clock_read_iops = stats.read_operations / elapsed_time_sec;
    stats.wall_clock_write_iops = stats.write_operations / elapsed_time_sec;
  }

  // Effective throughput
  if (read_time_sec > 0) {
    stats.effective_read_throughput = stats.read_bytes / read_time_sec;
    stats.effective_read_iops = stats.read_operations / read_time_sec;
  }

  if (write_time_sec > 0) {
    stats.effective_write_throughput = stats.write_bytes / write_time_sec;
    stats.effective_write_iops = stats.write_operations / write_time_sec;
  }

  if (total_io_time_sec > 0) {
    stats.effective_total_iops = (stats.read_operations + stats.write_operations) / total_io_time_sec;
  }

  // I/O utilization
  if (elapsed_time_ms > 0 && total_io_time_sec > 0) {
    double elapsed_time_sec = elapsed_time_ms / 1000.0;
    stats.io_utilization = total_io_time_sec / elapsed_time_sec;
  }
}

// Modular IO pattern classification - returns simple pattern string
std::string WPRRecorder::GetIOPattern(const DiskIOStats& stats) const {
  // Use thresholds from config
  double seq_heavy = metrics_config_.sequential_heavy_threshold;
  double rand_heavy = metrics_config_.random_heavy_threshold;

  double seq_ratio = stats.sequentiality_ratio;

  if (seq_ratio >= seq_heavy) {
    return "sequential";
  } else if (seq_ratio <= rand_heavy) {
    return "random";
  } else {
    return "mixed";
  }
}

// Stage-wise I/O filtering implementation
std::map<std::string, WPRRecorder::DiskIOStats>
WPRRecorder::ExtractStageWiseDiskIOStatsFromCSV(
    const std::string& csv_file,
    const std::map<std::string, std::pair<uint64_t, uint64_t>>& stage_timestamps,
    uint64_t wpr_start_time_us) {

  // Setup I/O assignment log file
  std::filesystem::path original_path(csv_file);
  std::string assignment_log = (original_path.parent_path() /
                                (original_path.stem().string() + "_io_assignment.log")).string();
  std::ofstream assignment_file(assignment_log);
  if (!assignment_file.is_open()) {
    std::cerr << "[WPR] WARNING: Failed to create I/O assignment log: " << assignment_log << std::endl;
  } else {
    assignment_file << "I/O Assignment Log (CSV: " << csv_file
                    << ", WPR start us: " << wpr_start_time_us << ")" << std::endl;
    assignment_file << "Stage boundaries (ms):" << std::endl;
  }

  bool has_invalid_bounds = false;

  // Predefined stage order for consistent validation
  std::vector<std::string> stage_order = {"Download", "Preparation", "DataVerification", "Benchmark", "DisplayResult"};

  for (const auto& stage_name : stage_order) {
    auto it = stage_timestamps.find(stage_name);
    if (it == stage_timestamps.end()) {
      continue;  // Stage not in timestamps, skip
    }
    const auto& times = it->second;
    bool has_invalid = (times.first == 0 || times.first >= times.second);

    if (has_invalid) {
      has_invalid_bounds = true;
      if (assignment_file.is_open()) {
        assignment_file << "  " << stage_name << ": [" << times.first << ", " << times.second << ") - INVALID!" << std::endl;
      }
    } else {
      if (assignment_file.is_open()) {
        double stage_start_ms = times.first / 1000.0;
        double stage_end_ms = times.second / 1000.0;
        double duration_ms = (times.second - times.first) / 1000.0;
        assignment_file << "  " << stage_name << ": [" << std::fixed << std::setprecision(3) << stage_start_ms << ", "
                       << std::fixed << std::setprecision(3) << stage_end_ms << ") ms"
                       << " (duration: " << std::fixed << std::setprecision(3) << duration_ms << " ms)" << std::endl;
      }
    }
  }

  if (has_invalid_bounds) {
    std::cerr << "[WPR] WARNING: Some stages have invalid timestamp boundaries!" << std::endl;
  }
  if (stage_timestamps.empty()) {
    std::cerr << "[WPR] ERROR: No stage timestamps provided!" << std::endl;
    std::map<std::string, DiskIOStats> stage_stats;
    return stage_stats;
  }

  std::map<std::string, DiskIOStats> stage_stats;

  // Initialize stats for each stage
  for (const auto& [stage_name, times] : stage_timestamps) {
    stage_stats[stage_name] = DiskIOStats();
  }

  // Generate filtered CSV filename (reuse original_path declared earlier)
  std::string filtered_csv = (original_path.parent_path() /
                              (original_path.stem().string() + "_filtered" + original_path.extension().string())).string();

  // Create filtered CSV containing only MLPerf process I/Os
  int kept_rows = 0;
  if (!CreateFilteredCSV(csv_file, filtered_csv, &kept_rows)) {
    // File error: the filtered file could not be created. Do not fall back to
    // the unfiltered CSV, as that would analyze all processes and produce
    // misleading metrics.
    std::cerr << "[WPR] ERROR: Failed to create filtered CSV: " << csv_file << std::endl;
    return stage_stats;
  }

  if (kept_rows == 0) {
    // Filtering succeeded but no MLPerf process I/Os were found. Nothing to
    // analyze; do not fall back to the unfiltered CSV.
    std::cerr << "[WPR] WARNING: No MLPerf process I/Os found; nothing to analyze." << std::endl;
    return stage_stats;
  }

  // Open the CSV file
  std::ifstream file(filtered_csv);
  if (!file.is_open()) {
    std::cerr << "[WPR] ERROR: Failed to open CSV file: " << filtered_csv << std::endl;
    return stage_stats;
  }

  std::string line;
  // Per-stage I/O counter used only for the assignment-log "I/O #" label.
  // Reset whenever the assigned stage changes so numbering restarts per stage.
  std::string last_assigned_stage;
  int stage_assigned_ios = 0;

  // Scan forward to the column-header row. xperf emits a metadata preamble
  // of variable length before the header, so detect it by content.
  bool header_found = false;
  while (std::getline(file, line)) {
    if (IsCsvHeaderRow(line)) {
      header_found = true;
      break;
    }
  }

  if (!header_found) {
    std::cerr << "[WPR] ERROR: Column header row not found in CSV: "
              << filtered_csv << std::endl;
    return stage_stats;
  }

  while (std::getline(file, line)) {

    // Trim whitespace
    line.erase(0, line.find_first_not_of(" \t\r\n"));
    line.erase(line.find_last_not_of(" \t\r\n") + 1);

    if (line.empty()) continue;

    // Parse CSV line
    std::vector<std::string> tokens;
    std::stringstream ss(line);
    std::string token;

    while (std::getline(ss, token, ',')) {
      token.erase(0, token.find_first_not_of(" \t\r\n"));
      token.erase(token.find_last_not_of(" \t\r\n") + 1);
      tokens.push_back(token);
    }

    // Expected columns (0-indexed):
    // 0: IO Type, 1: Start Time (us), 2: End Time (us), 3: IO Time (us),
    // 4: Disk SrvT (us), 5: IO Size (bytes), 6: Byte Offset, 7: Pri,
    // 8: QD/I, 9: QD/C, 10: IBCB, 11: IBCA, 12: IACB,
    // 13: Process Name (PID), 14: Disk, 15: Filename

    if (tokens.size() >= kMinCsvColumns) {
       // Get I/O start time in microseconds (same as CSV format)
      // CSV timestamps are relative to WPR start time, so convert to absolute timestamps
      double start_time_us = 0.0;
      double csv_relative_time_us = 0.0;
      double io_size = 0.0;
      double io_time_us = 0.0;
      double byte_offset = 0.0;
      
      try {
         //Convert string to doubles
        csv_relative_time_us = std::stod(tokens[1]);
        io_time_us = std::stod(tokens[3]);
        io_size = std::stod(tokens[5]);
        byte_offset = std::stod(tokens[6]);

        // Convert CSV relative timestamp to absolute timestamp
        start_time_us = csv_relative_time_us + wpr_start_time_us;
      } catch (...) {
        continue;
      }
      
      // Convert microseconds to milliseconds for internal calculations
      double start_time_ms = start_time_us / 1000.0;
      double io_time_ms = io_time_us / 1000.0;

      // Determine which stage this I/O belongs to based on start time only
      // I/O is included in a stage if its start time falls within stage boundaries
      std::string io_type = tokens[0];
      std::string lower_type = io_type;
      std::transform(lower_type.begin(), lower_type.end(), lower_type.begin(), ::tolower);

      // Determine which stage this I/O belongs to based on start time only
      bool is_read = (lower_type.find("read") != std::string::npos);
      bool is_write = (lower_type.find("write") != std::string::npos);

      // Find the stage this I/O belongs to (single pass). The I/O is assigned
      // to a stage if its start time falls within the stage's time window.
      std::string stage_name = FindStageForIO(start_time_us, stage_timestamps);

      if (!stage_name.empty()) {
        if (stage_name != last_assigned_stage) {
          last_assigned_stage = stage_name;
          stage_assigned_ios = 0;
        }
        stage_assigned_ios++;

        // Write one-line assignment log entry
        if (assignment_file.is_open()) {
          const auto& stage_bounds = stage_timestamps.at(stage_name);
          double abs_time_ms = start_time_us / 1000.0;
          double time_in_stage_ms = (start_time_us - stage_bounds.first) / 1000.0;
          assignment_file << "I/O #" << stage_assigned_ios
                          << " [" << stage_name << "]"
                          << " t=" << std::fixed << std::setprecision(3) << abs_time_ms << "ms"
                          << " in_stage=" << std::fixed << std::setprecision(3) << time_in_stage_ms << "ms"
                          << " csv_t=" << std::fixed << std::setprecision(3) << (csv_relative_time_us / 1000.0) << "ms"
                          << " " << io_type
                          << " " << static_cast<long long>(io_size) << "B" << std::endl;
        }

        auto& stats = stage_stats[stage_name];

        // Record the I/O type for EVERY I/O (read, write, or other) so that
        // io_types stays in sync with the parallel vectors below
        // (byte_offsets, io_sizes, start_times, ...). If io_types were only
        // pushed for read/write I/Os, a single unclassified I/O would make
        // the vector lengths differ, causing AnalyzeIOPattern to bail out
        // early and report 0% sequentiality.
        stats.io_types.push_back(io_type);

        if (is_read) {
          stats.read_bytes += io_size;
          stats.read_operations += 1.0;
          stats.read_time_ms += io_time_ms;
          stats.read_times.push_back(io_time_ms);
        } else if (is_write) {
          stats.write_bytes += io_size;
          stats.write_operations += 1.0;
          stats.write_time_ms += io_time_ms;
          stats.write_times.push_back(io_time_ms);
        }

        stats.start_times.push_back(start_time_ms);
        stats.end_times.push_back(start_time_ms + io_time_ms);
        stats.byte_offsets.push_back(byte_offset);
        stats.io_sizes.push_back(io_size);

        // I/O size distribution
        if (io_size < metrics_config_.small_io_max_size) {
          stats.small_ios++;
        } else if (io_size <= metrics_config_.medium_io_max_size) {
          stats.medium_ios++;
        } else {
          stats.large_ios++;
        }
      }
    }
  }
  file.close();
  
  // Calculate metrics for each stage
  for (auto& [stage_name, stats] : stage_stats) {
    // Calculate percentiles
    if (!stats.read_times.empty()) {
      stats.read_latency_p50 = CalculatePercentile(stats.read_times, 0.50);
      stats.read_latency_p90 = CalculatePercentile(stats.read_times, 0.90);
      stats.read_latency_p95 = CalculatePercentile(stats.read_times, 0.95);
      stats.read_latency_p99 = CalculatePercentile(stats.read_times, 0.99);
    }
    
    if (!stats.write_times.empty()) {
      stats.write_latency_p50 = CalculatePercentile(stats.write_times, 0.50);
      stats.write_latency_p90 = CalculatePercentile(stats.write_times, 0.90);
      stats.write_latency_p95 = CalculatePercentile(stats.write_times, 0.95);
      stats.write_latency_p99 = CalculatePercentile(stats.write_times, 0.99);
    }
    // Calculate throughput and IOPS
    CalculateThroughput(stats);
    
    // Calculate I/O pattern
    AnalyzeIOPattern(stats);

    // Classify workload
    ClassifyIOWorkload(stats);
  }

  // Close I/O assignment log file
  if (assignment_file.is_open()) {
    assignment_file.close();
  }

  return stage_stats;
}

void WPRRecorder::PrintStageWiseStats(
    const std::map<std::string, DiskIOStats>& stage_stats,
    const std::vector<std::string>& stage_order,
    const std::map<std::string, std::pair<uint64_t, uint64_t>>& stage_timestamps) const {

  std::cout << "\n========================================" << std::endl;
  std::cout << "Stage-wise I/O Statistics Report" << std::endl;
  std::cout << "========================================" << std::endl;

  // Iterate in the order specified by stage_order
  for (const auto& stage_name : stage_order) {
    auto it = stage_stats.find(stage_name);
    if (it == stage_stats.end()) {
      continue;  // Stage not found in stats, skip
    }
    const auto& stats = it->second;

    std::cout << "\n----------------------------------------" << std::endl;
    std::cout << "Stage: " << stage_name << std::endl;
    std::cout << "----------------------------------------" << std::endl;

    // Print stage duration
    auto timestamp_it = stage_timestamps.find(stage_name);
    if (timestamp_it != stage_timestamps.end()) {
      const auto& times = timestamp_it->second;
      bool has_valid_times = (times.first > 0 && times.first < times.second);
      if (has_valid_times) {
        double duration_ms = (times.second - times.first) / 1000.0;

        std::cout << "  Duration: " << std::fixed << std::setprecision(3)
                  << duration_ms << " ms" << std::endl;
        std::cout << std::endl;
      }
    }

    if (stats.read_operations == 0 && stats.write_operations == 0) {
      std::cout << "  No I/O operations recorded for this stage" << std::endl;
      continue;
    }

    std::cout << "I/O Operations:" << std::endl;
    std::cout << "  Read Operations:  " << static_cast<int>(stats.read_operations) << std::endl;
    std::cout << "  Write Operations: " << static_cast<int>(stats.write_operations) << std::endl;
    std::cout << "  Total Operations: " << static_cast<int>(stats.read_operations + stats.write_operations) << std::endl;

    std::cout << "\nData Volume:" << std::endl;
    std::cout << "  Read Bytes:  " << FormatBytes(stats.read_bytes) << std::endl;
    std::cout << "  Write Bytes: " << FormatBytes(stats.write_bytes) << std::endl;
    std::cout << "  Total Bytes: " << FormatBytes(stats.read_bytes + stats.write_bytes) << std::endl;

    std::cout << "\nThroughput (Wall Clock):" << std::endl;
    std::cout << "  Read Throughput:  " << FormatBytes(stats.wall_clock_read_throughput) << "/s" << std::endl;
    std::cout << "  Write Throughput: " << FormatBytes(stats.wall_clock_write_throughput) << "/s" << std::endl;
    std::cout << "  Total Throughput: " << FormatBytes(stats.wall_clock_read_throughput + stats.wall_clock_write_throughput) << "/s" << std::endl;

    std::cout << "\nIOPS (Wall Clock):" << std::endl;
    std::cout << "  Read IOPS:  " << std::fixed << std::setprecision(2) << stats.wall_clock_read_iops << std::endl;
    std::cout << "  Write IOPS: " << std::fixed << std::setprecision(2) << stats.wall_clock_write_iops << std::endl;
    std::cout << "  Total IOPS: " << std::fixed << std::setprecision(2) << stats.wall_clock_total_iops << std::endl;

    std::cout << "\nLatency (Percentiles):" << std::endl;
    std::cout << "  Read P50:  " << std::fixed << std::setprecision(3) << stats.read_latency_p50 << " ms" << std::endl;
    std::cout << "  Read P90:  " << std::fixed << std::setprecision(3) << stats.read_latency_p90 << " ms" << std::endl;
    std::cout << "  Read P95:  " << std::fixed << std::setprecision(3) << stats.read_latency_p95 << " ms" << std::endl;
    std::cout << "  Read P99:  " << std::fixed << std::setprecision(3) << stats.read_latency_p99 << " ms" << std::endl;
    std::cout << "  Write P50: " << std::fixed << std::setprecision(3) << stats.write_latency_p50 << " ms" << std::endl;
    std::cout << "  Write P90: " << std::fixed << std::setprecision(3) << stats.write_latency_p90 << " ms" << std::endl;
    std::cout << "  Write P95: " << std::fixed << std::setprecision(3) << stats.write_latency_p95 << " ms" << std::endl;
    std::cout << "  Write P99: " << std::fixed << std::setprecision(3) << stats.write_latency_p99 << " ms" << std::endl;

    std::cout << "\nI/O Pattern Analysis:" << std::endl;
    std::cout << "  Pattern: " << GetIOPattern(stats) << std::endl;
    std::cout << "  Workload: " << stats.io_workload_type << std::endl;
    std::cout << "  Sequentiality: " << std::fixed << std::setprecision(3) << (stats.sequentiality_ratio * 100) << "%" << std::endl;

    std::cout << "\nI/O Size Distribution:" << std::endl;
    std::cout << "  Small I/Os (<4KB):  " << stats.small_ios << std::endl;
    std::cout << "  Medium I/Os (4-64KB): " << stats.medium_ios << std::endl;
    std::cout << "  Large I/Os (>64KB):  " << stats.large_ios << std::endl;

  }

}

bool WPRRecorder::SaveStageWiseStatsToJSON(
    const std::map<std::string, DiskIOStats>& stage_stats,
    const std::string& output_file) {
  
  try {
    nlohmann::json root;
    
    for (const auto& [stage_name, stats] : stage_stats) {
      nlohmann::json stage_json;
      
      stage_json["read_bytes"] = stats.read_bytes;
      stage_json["write_bytes"] = stats.write_bytes;
      stage_json["read_operations"] = stats.read_operations;
      stage_json["write_operations"] = stats.write_operations;
      stage_json["read_time_ms"] = stats.read_time_ms;
      stage_json["write_time_ms"] = stats.write_time_ms;
      
      stage_json["read_latency_p50_ms"] = stats.read_latency_p50;
      stage_json["read_latency_p90_ms"] = stats.read_latency_p90;
      stage_json["read_latency_p95_ms"] = stats.read_latency_p95;
      stage_json["read_latency_p99_ms"] = stats.read_latency_p99;
      stage_json["write_latency_p50_ms"] = stats.write_latency_p50;
      stage_json["write_latency_p90_ms"] = stats.write_latency_p90;
      stage_json["write_latency_p95_ms"] = stats.write_latency_p95;
      stage_json["write_latency_p99_ms"] = stats.write_latency_p99;
      
      stage_json["wall_clock_read_throughput"] = stats.wall_clock_read_throughput;
      stage_json["wall_clock_write_throughput"] = stats.wall_clock_write_throughput;
      stage_json["wall_clock_total_iops"] = stats.wall_clock_total_iops;
      stage_json["wall_clock_read_iops"] = stats.wall_clock_read_iops;
      stage_json["wall_clock_write_iops"] = stats.wall_clock_write_iops;
      
      stage_json["effective_read_throughput"] = stats.effective_read_throughput;
      stage_json["effective_write_throughput"] = stats.effective_write_throughput;
      stage_json["effective_total_iops"] = stats.effective_total_iops;
      stage_json["effective_read_iops"] = stats.effective_read_iops;
      stage_json["effective_write_iops"] = stats.effective_write_iops;
      
      stage_json["io_utilization"] = stats.io_utilization;
      stage_json["io_pattern"] = GetIOPattern(stats);
      stage_json["io_workload_type"] = stats.io_workload_type;
      stage_json["sequentiality_ratio"] = stats.sequentiality_ratio;
      stage_json["strict_sequential_ios"] = stats.strict_sequential_ios;

      root[stage_name] = stage_json;
    }
    
    // Strip any extension from the base output file so that a caller passing
    // "path/file.json" produces "path/file_stage_wise.json" rather than
    // "path/file.json_stage_wise.json".
    std::filesystem::path json_base(output_file);
    json_base.replace_extension();
    std::string json_file = json_base.string() + "_stage_wise.json";
    std::ofstream out(json_file);
    if (!out.is_open()) {
      std::cerr << "[WPR] Failed to open JSON file for writing: " << json_file << std::endl;
      return false;
    }
    
    out << root.dump(2);
    out.close();
    return true;
    
  } catch (const std::exception& e) {
    std::cerr << "[WPR] Error saving stage-wise stats to JSON: " << e.what() << std::endl;
    return false;
  }
}

}  // namespace cil
