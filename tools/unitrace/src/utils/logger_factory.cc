//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include "logger_factory.h"

#if CXX_STD_FILESYSTEM_EXPERIMENTAL
#include <experimental/filesystem>
#define CXX_STD_FILESYSTEM_NAMESPACE std::experimental::filesystem
#else /* CXX_STD_FILESYSTEM_EXPERIMENTAL */
#include <filesystem>
#define CXX_STD_FILESYSTEM_NAMESPACE std::filesystem
#endif /* CXX_STD_FILESYSTEM_EXPERIMENTAL */

#include <cstdlib>
#include <thread>
#include <vector>

void RestrictPathPermissions(const std::string& path, bool is_directory) {
    if (path.empty()) return;

    std::error_code ec;    // best effort: never fatal
    const auto perms = is_directory
        ? CXX_STD_FILESYSTEM_NAMESPACE::perms::owner_all               // 0700
        : (CXX_STD_FILESYSTEM_NAMESPACE::perms::owner_read |
           CXX_STD_FILESYSTEM_NAMESPACE::perms::owner_write);          // 0600
    // No perm_options: the default replaces, and std::experimental::filesystem
    // has no perm_options.
    CXX_STD_FILESYSTEM_NAMESPACE::permissions(path, perms, ec);
}

std::string LoggerFactory::SanitizePathComponent(const std::string& value, const char* fallback) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        const bool allowed = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        // '/', '\\', NUL and anything else become '_': never a new path component.
        out.push_back(allowed ? static_cast<char>(c) : '_');
    }

    // "." and ".." pass the filter but still traverse.
    if (out.empty() || out == "." || out == "..") {
        return fallback;
    }
    return out;
}

// LoggerFactory base constructor
LoggerFactory::LoggerFactory(uint32_t app_id)
    // Initializers follow declaration order (-Wreorder).
    : app_id_(app_id),
      app_name_(ComputeAppName()),
      // The name is kept as is for traces; only the path copy is sanitized.
      app_path_name_(SanitizePathComponent(app_name_, "unitrace")),
      rank_(SanitizePathComponent(
          (utils::GetEnv("PMI_RANK").empty()) ? utils::GetEnv("PMIX_RANK") : utils::GetEnv("PMI_RANK"),
          "")),
      dir_path_("")
{}

// LoggerFactory directory creation helper
bool LoggerFactory::CreateDirectory(const std::string& dir) const {
    if (dir.empty()) return true;  // nothing to create

#ifdef __linux__
    if (!UniLogger::CreatePrivateDirectory(dir)) {
        std::cerr << "[ERROR] Failed to create directory '" << dir << "': "
                  << std::strerror(errno) << std::endl;
        return false;
    }
    return true;
#else
    try {
        CXX_STD_FILESYSTEM_NAMESPACE::path target(dir);
        std::error_code ec;
        if (CXX_STD_FILESYSTEM_NAMESPACE::exists(target)) {
            return CXX_STD_FILESYSTEM_NAMESPACE::is_directory(target, ec);
        }

        // Only directories this call creates are tightened; existing parents are untouched.
        std::vector<CXX_STD_FILESYSTEM_NAMESPACE::path> missing;
        for (auto p = target; !p.empty() && !CXX_STD_FILESYSTEM_NAMESPACE::exists(p);
             p = p.parent_path()) {
            missing.push_back(p);
            if (p == p.parent_path()) break;    // reached the root
        }

        if (!CXX_STD_FILESYSTEM_NAMESPACE::create_directories(target, ec) || ec) {
            // Lost a race or failed: this call created nothing to tighten.
            return CXX_STD_FILESYSTEM_NAMESPACE::is_directory(target, ec);
        }

        for (const auto& p : missing) {
            RestrictPathPermissions(p.string(), /* is_directory = */ true);
        }
        return true;
    } catch (const std::exception& e) {
        std::cerr << "[ERROR] Failed to create directory '" << dir << "': " << e.what() << std::endl;
        return false;
    }
#endif
}

// LoggerFactory directory removal helper: remove the directory only if it exists and is empty
void LoggerFactory::RemoveDirectoryIfEmpty(const std::string& dir) const {
    if (dir.empty()) return;

    try {
        if (CXX_STD_FILESYSTEM_NAMESPACE::exists(dir) &&
            CXX_STD_FILESYSTEM_NAMESPACE::is_directory(dir) &&
            CXX_STD_FILESYSTEM_NAMESPACE::is_empty(dir)) {
            CXX_STD_FILESYSTEM_NAMESPACE::remove(dir);
        }
    } catch (const std::exception& e) {
        std::cerr << "[WARNING] Failed to remove directory '" << dir << "': " << e.what() << std::endl;
    }
}

// Where a run's per-kernel artifacts of one kind are written. See the declaration of
// GetDisasmDirPath() for why this is not under UNITRACE_DataDir.
std::string LoggerFactory::GetArtifactDirPath(const std::string& name) const {
    // The result directory, or in legacy mode the -o file's directory, else
    // UNITRACE_TraceOutputDir; the current directory when none is set.
    std::string report_dir = GetReportDirPath();
    std::string dir = report_dir.empty() ? std::string(".") : report_dir;
    dir += "/" + name;
    // A result directory is already per-run (app name and pid are in its name), but
    // a legacy output directory is shared, so qualify it there to keep concurrent
    // runs - and the ranks of one MPI run - from writing into each other's files.
    if (IsLegacy()) {
        dir += "." + std::to_string(app_id_);
        if (!rank_.empty()) {
            dir += "." + rank_;
        }
    }
    CreateDirectory(dir);
    return dir;
}

std::string LoggerFactory::GetDisasmDirPath() const {
    disasm_dir_path_ = GetArtifactDirPath("asm");
    return disasm_dir_path_;
}

std::string LoggerFactory::GetSourceDirPath() const {
    source_dir_path_ = GetArtifactDirPath("src");
    return source_dir_path_;
}

// See the declaration for the naming and why the pid is part of it.
std::string LoggerFactory::GetDisasmFileName(const std::string& disasm_dir, int32_t device_id,
                                             uint32_t pid, uint64_t kernel_id,
                                             const std::string& ext) const {
    return disasm_dir + "/" + std::to_string(device_id) + "." + std::to_string(pid) + "." +
           std::to_string(kernel_id) + "." + ext;
}

// See the declaration for why this is shared and why there is no device id in it.
std::string LoggerFactory::GetModuleBinaryFileName(uint32_t pid, uint32_t index) const {
    return (IsLegacy() ? ".module." : "module_") + std::to_string(pid) + "." +
           std::to_string(index) + ".bin";
}

// See the declaration for what this is the counterpart of.
uint32_t LoggerFactory::GetFileNamePid(const std::string& path) {
    const std::string ext = ".txt";
    if (path.size() <= ext.size() || path.compare(path.size() - ext.size(), ext.size(), ext) != 0) {
        return 0;
    }

    // The field before the extension, which is where the writer put its app id.
    size_t end = path.size() - ext.size();
    size_t begin = path.rfind('.', end - 1);
    if (begin == std::string::npos) {
        return 0;
    }
    ++begin;

    // Digits only: rejecting anything else keeps a name of some other shape from
    // yielding a pid that happens to parse, which would be read as another rank's.
    if (begin == end) {
        return 0;
    }
    for (size_t i = begin; i < end; ++i) {
        if (path[i] < '0' || path[i] > '9') {
            return 0;
        }
    }

    return static_cast<uint32_t>(std::strtoul(path.substr(begin, end - begin).c_str(), nullptr, 10));
}

// LoggerFactory singleton implementation
LoggerFactory* LoggerFactory::Create(uint32_t app_id) {
    static std::unique_ptr<LoggerFactory> instance;
    if (!instance) {
        if (app_id == (std::numeric_limits<uint32_t>::max)()) {
            app_id = utils::GetPid();
        }

        const char* env = std::getenv("UNITRACE_UseResultDirectory");
        if (env && std::string(env) == "1") {
            instance = std::make_unique<ResultDirLoggerFactory>(app_id);
        } else {
            std::string value = utils::GetEnv("UNITRACE_LogToFile");
            std::string log_file;
            if (!value.empty() && value == "1") {
                log_file = utils::GetEnv("UNITRACE_LogFilename");
                UNITRACE_ASSERT(!log_file.empty());
            }
            instance = std::make_unique<LegacyLoggerFactory>(app_id, log_file);
        }
    }
    else {
        if (app_id != (std::numeric_limits<uint32_t>::max)()) {
            instance->SetAppId(app_id);
        }
    }
    return instance.get();
}

std::shared_ptr<UniLogger> LoggerFactory::GetLoggerImpl(LoggerType type, int32_t device_id, bool lazy_flush, bool lock_free, bool binary) const {
    std::lock_guard<std::mutex> guard(mutex_);

    auto key = std::make_tuple(type, device_id, binary);
    auto it = loggers_.find(key);
    if (it != loggers_.end()) {
        return it->second;
    }
    std::string filename = GenerateLogFileName(type, device_id);
    auto logger = std::make_shared<UniLogger>(filename, lazy_flush, lock_free, binary);
#ifndef __linux__
    // Linux applies permissions to the opened descriptor in UniLogger.
    if (logger->IsLogToFile()) {
        RestrictPathPermissions(filename, /* is_directory = */ false);
    }
#endif
    loggers_[key] = logger;
    return logger;
}

void LegacyLoggerFactory::AdjustLoggerTypeAndDeviceId(LoggerType& type, int32_t& device_id) const {
    
    if (type == LOGGER_TYPE_TRACE_HOST_TIMING ||
        type == LOGGER_TYPE_TRACE_DEVICE_TIMING ||
        type == LOGGER_TYPE_TRACE_DEVICE_SUBMISSION ||
        type == LOGGER_TYPE_TRACE_CALL_LOGGING ||
        type == LOGGER_TYPE_TRACE_DEVICE_TIMELINE ||
        type == LOGGER_TYPE_TRACE_CCL_SUMMARY_REPORT) {
        type = LOGGER_TYPE_LEGACY_SHARED_TRACE;
    }

    if (type == LOGGER_TYPE_METRICS_QUERY || type == LOGGER_TYPE_METRICS_SAMPLING) {
        device_id = -1;
    }
}

std::shared_ptr<UniLogger> LegacyLoggerFactory::GetDeviceLogger(LoggerType type, int32_t device_id, bool lazy_flush, bool lock_free, bool binary) const{
    AdjustLoggerTypeAndDeviceId(type, device_id);
    return GetLoggerImpl(type, device_id, lazy_flush, lock_free, binary);
}

std::string LoggerFactory::ComputeAppName(void) {
#ifdef _WIN32
    char str[256];
    if (GetModuleFileNameA(nullptr, str, sizeof(str))) {
        std::string name(str);
        // Remove path
        auto pos = name.find_last_of('\\');
        if (pos != std::string::npos) {
            name = name.substr(pos + 1);
        }
        // Remove .exe extension if present (case-insensitive)
        auto ext_pos = name.find_last_of('.');
        if (ext_pos != std::string::npos) {
            std::string ext = name.substr(ext_pos);
            for (auto& c : ext) c = tolower(c);
            if (ext == ".exe") {
                name = name.substr(0, ext_pos);
            }
        }
        return name;
    }
#else /* _WIN32 */
    std::ifstream comm("/proc/self/comm");
    if (comm) {
        std::string name;
        std::getline(comm, name);
        comm.close();
        if (!name.empty()) {
            return std::move(name);
        }
    }
#endif /* _WIN32 */
    return "unitrace";
}

// LegacyLoggerFactory constructor
LegacyLoggerFactory::LegacyLoggerFactory(uint32_t app_id, const std::string& log_file)
    : LoggerFactory(app_id), log_file_(log_file) {
    std::string dir = utils::GetEnv("UNITRACE_TraceOutputDir");
    if (!dir.empty()) {
        CreateDirectory(dir);
        dir_path_ = dir;
    }
}

std::string LegacyLoggerFactory::GetReportDirPath() const {
    CXX_STD_FILESYSTEM_NAMESPACE::path report(log_file_);
    if (!report.has_parent_path()) {
        return dir_path_;
    }
    // Resolve before taking the parent: the parent of a drive-relative Windows path
    // such as "C:file" is "C:", which would put the directory at the drive root
    // rather than in that drive's current directory. (No error_code overload: the
    // experimental filesystem has none.)
    try {
        return CXX_STD_FILESYSTEM_NAMESPACE::absolute(report).parent_path().string();
    } catch (const std::exception&) {
        return report.parent_path().string();
    }
}

// LegacyLoggerFactory helpers
std::string LegacyLoggerFactory::GetLogFileName(const std::string& logfile, uint32_t pid) const {
    if (logfile.empty()) {
        return logfile;
    }

    // Locate the file-extension dot to insert the pid before it. Only treat a
    // '.' as the extension separator when it is part of the file name (i.e.
    // after the last path separator); otherwise a dotted parent directory name
    // (e.g. ".../applications.analyzers.profilingtoolsinterfaces.sdk/...") would
    // be mistaken for the extension and corrupt the path.
    size_t pos = logfile.find_last_of('.');
    if (pos != std::string::npos &&
        logfile.find_first_of("/\\", pos) != std::string::npos) {
        pos = std::string::npos;
    }

    std::string result;
    if (pos == std::string::npos) {
        result = logfile;
    } else {
        result = logfile.substr(0, pos);
    }

    if (pid == (std::numeric_limits<uint32_t>::max)()) {
        pid = utils::GetPid();
    }
    result += "." + std::to_string(pid);

    if (!rank_.empty()) {
        result += "." + rank_;
    }

    if (pos != std::string::npos) {
        result += logfile.substr(pos);
    }

    return result;
}

std::string LegacyLoggerFactory::GetMetricsFileName(const std::string& log_file, uint32_t app_id) const{
    if (log_file.empty()) {
        return log_file;
    }
    // Insert ".metrics" before the file extension. Use the LAST '.' so that
    // dots in parent directory names (e.g. a path like
    // ".../applications.analyzers.profilingtoolsinterfaces.sdk/...") are not
    // mistaken for the extension separator, which would produce a bogus path.
    size_t pos = log_file.find_last_of('.');
    // Guard against a '.' that belongs to a directory rather than the file name
    // (i.e. there is a path separator after it).
    if (pos != std::string::npos &&
        log_file.find_first_of("/\\", pos) != std::string::npos) {
        pos = std::string::npos;
    }

    std::string result;
    if (pos == std::string::npos) {
        result = log_file;
    } else {
        result = log_file.substr(0, pos);
    }

    result += ".metrics";

    if (app_id == (std::numeric_limits<uint32_t>::max)()) {
        app_id = utils::GetPid();
    }
    result += "." + std::to_string(app_id);

    if (!rank_.empty()) {
        result += "." + rank_;
    }

    if (pos != std::string::npos) {
        result += log_file.substr(pos);
    }

    return result;
}

std::string LegacyLoggerFactory::GetChromeTraceFileName() const {
    std::string filename = app_path_name_;
    if (!dir_path_.empty()) {
        filename = (dir_path_ + '/' + filename);
    }

    if (!rank_.empty()) {
        return filename + "." + std::to_string(utils::GetPid()) + "." + rank_ + "." + TimelineTraceExt();
    }
    return filename + "." + std::to_string(utils::GetPid()) + "." + TimelineTraceExt();
}

// LegacyLoggerFactory::GenerateLogFileName implementation
std::string LegacyLoggerFactory::GenerateLogFileName(LoggerType type, int32_t device_id) const {
    switch (type) {
        case LOGGER_TYPE_LEGACY_SHARED_TRACE:
        case LOGGER_TYPE_TRACE_HOST_TIMING:
        case LOGGER_TYPE_TRACE_DEVICE_TIMING:
        case LOGGER_TYPE_TRACE_DEVICE_SUBMISSION:
        case LOGGER_TYPE_TRACE_CALL_LOGGING:
        case LOGGER_TYPE_TRACE_CCL_SUMMARY_REPORT:
        case LOGGER_TYPE_TRACE_DEVICE_TIMELINE:
            return GetLogFileName(log_file_, app_id_);
        case LOGGER_TYPE_CHROME_TRACE_UNITRACE:
            return GetChromeTraceFileName();
        case LOGGER_TYPE_METRICS_QUERY:
        case LOGGER_TYPE_METRICS_SAMPLING:
            return GetMetricsFileName(log_file_, app_id_);
        case LOGGER_TYPE_KPROPS:
            return GetDataDirPath() + "/.kprops."  + std::to_string(device_id) + "." + std::to_string(app_id_) + ".txt";
        case LOGGER_TYPE_KTIME:
            return GetDataDirPath() + "/.ktime."  + std::to_string(device_id) + "." + std::to_string(app_id_) + ".txt";
        case LOGGER_TYPE_METRICS_QUERY_TEMP:
            return GetDataDirPath() + "/.metrics." + std::to_string(app_id_) + ".q";
        case LOGGER_TYPE_METRICS_SAMPLING_TEMP:
            {
                std::string metric_group = utils::GetEnv("UNITRACE_MetricGroup");
                return GetDataDirPath() + "/." + std::to_string(device_id) + "." + metric_group + "." + std::to_string(app_id_) + ".t";
            }
        case LOGGER_TYPE_KMD_TRACE:
            return GetLogFileName("oskmd.json", app_id_);
        default:
            UNITRACE_ASSERT(false);
            return "";
    }
}

#ifdef _WIN32
// For windows - father process need to find .q file that was created by child process
// returns pair of <temporary file path, final file path>
std::pair<std::string, std::string> LegacyLoggerFactory::SearchRawMetricFiles(uint32_t pid) const {
    std::pair<std::string, std::string> result;

    std::string temp_file = GetDataDirPath() + "/.metrics." + std::to_string(pid) + ".q";
    std::string final_file = GetMetricsFileName(log_file_, pid);
    result = std::make_pair(temp_file, final_file);
    return result;
}
#endif // _WIN32

// Father process need to find all temp files that were created by child process in order to create final metrics file
std::vector<std::string> LegacyLoggerFactory::SearchFilesByType(LoggerType type, int32_t device_id) const {
    std::vector<std::string> result;
    std::string prefix;
    switch (type)
    {
        case LOGGER_TYPE_KPROPS:
            prefix = ".kprops.";
            break;
        // Nothing searches for .asm files: they are results, written under
        // GetDisasmDirPath() rather than into the data directory this searches, and
        // the process that writes them is the one that built them, so it has the
        // paths already.
        case LOGGER_TYPE_KTIME:
            prefix = ".ktime.";
            break;
        default:
            std::cerr << "[ERROR] LegacyLoggerFactory::SearchFilesByType Unknown invalid type: " << type << std::endl;
            return result;
    }
    
    std::string data_dir_path = GetDataDirPath(false);
    if (!data_dir_path.empty() && CXX_STD_FILESYSTEM_NAMESPACE::exists(data_dir_path) && CXX_STD_FILESYSTEM_NAMESPACE::is_directory(data_dir_path)) {
        for (const auto& e : CXX_STD_FILESYSTEM_NAMESPACE::directory_iterator(CXX_STD_FILESYSTEM_NAMESPACE::path(data_dir_path))) {
            if (e.path().filename().string().find(prefix + std::to_string(device_id)) == 0) {
                result.push_back(e.path().string());
            }
        }
    }
    return result;
}

std::shared_ptr<UniLogger> ResultDirLoggerFactory::GetDeviceLogger(LoggerType type, int32_t device_id, bool lazy_flush, bool lock_free, bool binary) const{
    return GetLoggerImpl(type, device_id, lazy_flush, lock_free, binary);
}

// ResultDirLoggerFactory constructor
ResultDirLoggerFactory::ResultDirLoggerFactory(uint32_t app_id)
    : LoggerFactory(app_id) {
    result_dir_ = utils::GetEnv("UNITRACE_ResultDirectory");
    if (result_dir_.empty()) {
        std::cerr << "[ERROR] Result directory is missing or not specified." << std::endl;
        exit(-1);
    }
    SetResultDirPaths();
}

// Derive the per-process result directory from result_dir_, rank and app_id_,
// and make sure it exists. Shared by the constructor and OnAppIdChanged().
void ResultDirLoggerFactory::SetResultDirPaths() {
    std::string dir = result_dir_;
    dir += "/";
    if (!rank_.empty()) {
        dir += "rank_" + rank_ + ".";
    }

    dir += app_path_name_ + "." + std::to_string(app_id_);

    dir_path_ = dir;
    metrics_dir_path_ = dir + "/metrics";
    CreateDirectory(dir_path_);
}

void ResultDirLoggerFactory::OnAppIdChanged() {
    SetResultDirPaths();
}

// ResultDirLoggerFactory destructor: on application exit, remove the directories
// created for this run if they are empty (i.e. nothing was actually logged).
ResultDirLoggerFactory::~ResultDirLoggerFactory() {
    // Release any loggers so their files are closed before we inspect the
    // directories for emptiness.
    loggers_.clear();

    // Remove the subdirectories first so that their removal may in turn leave the
    // parent result directory empty and eligible for removal. disasm_dir_path_ is
    // empty unless GetDisasmDirPath() was called, and the directory it names can be
    // empty even then: it is created before the first .asm file is written, and every
    // file may still have failed to open. The same goes for source_dir_path_ and the
    // first copied source.
    RemoveDirectoryIfEmpty(metrics_dir_path_);
    RemoveDirectoryIfEmpty(disasm_dir_path_);
    RemoveDirectoryIfEmpty(source_dir_path_);
    RemoveDirectoryIfEmpty(dir_path_);
}

std::string ResultDirLoggerFactory::GetTraceLogFileName(LoggerType type) const{
    std::string filename;

    switch (type) {
        case LOGGER_TYPE_TRACE_HOST_TIMING:
            filename = "host_timing.txt";
            break;
        case LOGGER_TYPE_TRACE_DEVICE_TIMING:
            filename = "device_timing.txt";
            break;
        case LOGGER_TYPE_TRACE_DEVICE_SUBMISSION:
            filename = "device_submission.txt";
            break;
        case LOGGER_TYPE_TRACE_CALL_LOGGING:
            filename = "call_logging.txt";
            break;
        case LOGGER_TYPE_TRACE_CCL_SUMMARY_REPORT:
            filename = "ccl_summary_report.txt";
            break;
        case LOGGER_TYPE_TRACE_DEVICE_TIMELINE:
            filename = "device_timeline.txt";
            break;
        case LOGGER_TYPE_KMD_TRACE:
            filename = "oskmd.json";
            break;
        default:
            std::cerr << "[ERROR] ResultDirLoggerFactory::GetTraceLogFileName Unknown logger type: " << type << std::endl;
            break;
    }

    return dir_path_ + '/' + filename;
}

// ResultDirLoggerFactory::GenerateLogFileName implementation
std::string ResultDirLoggerFactory::GenerateLogFileName(LoggerType type, int32_t device_id) const {
    switch (type) {
        case LOGGER_TYPE_CONFIG:
            return dir_path_ + '/' + "run_config.json";
        case LOGGER_TYPE_TRACE_HOST_TIMING:
        case LOGGER_TYPE_TRACE_DEVICE_TIMING:
        case LOGGER_TYPE_TRACE_DEVICE_SUBMISSION:
        case LOGGER_TYPE_TRACE_CALL_LOGGING:
        case LOGGER_TYPE_TRACE_CCL_SUMMARY_REPORT:
        case LOGGER_TYPE_TRACE_DEVICE_TIMELINE:
        case LOGGER_TYPE_KMD_TRACE:
            return GetTraceLogFileName(type);
        case LOGGER_TYPE_CHROME_TRACE_UNITRACE:
            return dir_path_ + "/chrome_trace." + TimelineTraceExt();
        case LOGGER_TYPE_METRICS_QUERY:
            CreateDirectory(metrics_dir_path_);
            return metrics_dir_path_ + "/metrics_" + std::to_string(device_id) + ".csv";
        case LOGGER_TYPE_METRICS_SAMPLING:
            CreateDirectory(metrics_dir_path_);
            return metrics_dir_path_ + "/metrics_" + std::to_string(device_id) + ".csv";
        case LOGGER_TYPE_KPROPS:
            return GetDataDirPath() + "/kprops_" + std::to_string(device_id) + "." + std::to_string(app_id_) +  ".txt";
        case LOGGER_TYPE_KTIME:
            return GetDataDirPath() + "/ktime_" + std::to_string(device_id) + "." + std::to_string(app_id_) + ".txt";
        case LOGGER_TYPE_METRICS_QUERY_TEMP:
            return GetDataDirPath() + "/metrics." + std::to_string(app_id_) + ".q";
        case LOGGER_TYPE_METRICS_SAMPLING_TEMP:
            {
                std::string metric_group = utils::GetEnv("UNITRACE_MetricGroup");
                return GetDataDirPath() + "/" + std::to_string(device_id) + "." + metric_group + "." + std::to_string(app_id_) + ".t";
            }
        default:
            UNITRACE_ASSERT(false);
            return "";
    }
}

#ifdef _WIN32
// for windows - father process need to find .q file that was created by child process and prepare final metrics files
std::pair<std::string, std::string> ResultDirLoggerFactory::SearchRawMetricFiles(uint32_t pid) const {
    std::pair<std::string, std::string> result;
    std::string temp_file = GetDataDirPath() + "/metrics." + std::to_string(pid) + ".q";
    if (result_dir_.empty() || !CXX_STD_FILESYSTEM_NAMESPACE::exists(result_dir_) || !CXX_STD_FILESYSTEM_NAMESPACE::is_directory(result_dir_)) {
        return result;
    }

    for (const auto& entry : CXX_STD_FILESYSTEM_NAMESPACE::directory_iterator(result_dir_)) {
        if (entry.is_directory()) {
            std::string dirname = entry.path().filename().string();
            if (dirname.find(std::to_string(pid)) != std::string::npos) {
                CXX_STD_FILESYSTEM_NAMESPACE::path metrics_path = entry.path() / "metrics";
                CreateDirectory(metrics_path.string());
                std::string csv_file = (metrics_path / "metrics.csv").string();
                result = std::make_pair(temp_file, csv_file);
                break;
            }
        }
    }
    return result;
}
#endif // _WIN32

std::vector<std::string> ResultDirLoggerFactory::SearchFilesByType(LoggerType type, int32_t device_id) const {
    std::vector<std::string> result;
    std::string prefix;

    switch (type)
    {
        case LOGGER_TYPE_KPROPS:
            prefix = "kprops_";
            break;
        // No .asm search here either: see the note in the Legacy counterpart.
        case LOGGER_TYPE_KTIME:
            prefix = "ktime_";
            break;
        default:
            std::cerr << "[ERROR] ResultDirLoggerFactory::SearchFilesByType Unknown invalid type: " << type << std::endl;
            return result;
    }

    std::string data_dir_path = GetDataDirPath(false);
    if (!data_dir_path.empty() && CXX_STD_FILESYSTEM_NAMESPACE::exists(data_dir_path) && CXX_STD_FILESYSTEM_NAMESPACE::is_directory(data_dir_path)) {
        for (const auto& e : CXX_STD_FILESYSTEM_NAMESPACE::directory_iterator(CXX_STD_FILESYSTEM_NAMESPACE::path(data_dir_path))) {
            if (e.path().filename().string().find(prefix + std::to_string(device_id)) == 0) {
                result.push_back(e.path().string());
            }
        }
    }
    return result;
}

void LoggerFactory::CloseTraceLoggers() const {
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& entry : loggers_) {
        switch (std::get<0>(entry.first)) {
            // Metric and temp loggers stay open: the parent process finalizes
            // them through the metric flush handshake, not here.
            case LOGGER_TYPE_METRICS_SAMPLING:
            case LOGGER_TYPE_METRICS_SAMPLING_TEMP:
            case LOGGER_TYPE_METRICS_QUERY:
            case LOGGER_TYPE_METRICS_QUERY_TEMP:
            case LOGGER_TYPE_KPROPS:
            case LOGGER_TYPE_KTIME:
                continue;
            default:
                if (entry.second) {
                    entry.second->Close();
                }
        }
    }
}

bool LoggerFactory::IsLegacy() const {
    return dynamic_cast<const LegacyLoggerFactory*>(this) != nullptr;
}

#ifndef _WIN32
void LoggerFactory::ReopenAfterFork() {
    SetAppId(utils::GetPid());
    OnAppIdChanged();
    // Uncontended in the single-threaded child; keeps loggers_ access under mutex_.
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& entry : loggers_) {
        const LoggerType type = std::get<0>(entry.first);
        switch (type) {
            case LOGGER_TYPE_METRICS_SAMPLING:
            case LOGGER_TYPE_METRICS_SAMPLING_TEMP:
            case LOGGER_TYPE_METRICS_QUERY:
            case LOGGER_TYPE_METRICS_QUERY_TEMP:
            case LOGGER_TYPE_KPROPS:
            case LOGGER_TYPE_KTIME:
                continue;
            default:
                if (entry.second) {
                    entry.second->ReopenAfterFork(GenerateLogFileName(type, std::get<1>(entry.first)));
                }
        }
    }
}

void LoggerFactory::LockForFork() const {
    mutex_.lock();
    for (const auto& entry : loggers_) {
        if (entry.second) {
            entry.second->LockForFork();
        }
    }
}

void LoggerFactory::UnlockAfterFork() const {
    // Adopt mutex_, locked in LockForFork(), so it is released on exit.
    std::lock_guard<std::mutex> guard(mutex_, std::adopt_lock);
    // coverity[missing_lock]
    for (const auto& entry : loggers_) {
        if (entry.second) {
            entry.second->UnlockAfterFork();
        }
    }
}
#endif /* _WIN32 */

bool LoggerFactory::IsResultDir() const {
    return dynamic_cast<const ResultDirLoggerFactory*>(this) != nullptr;
}
