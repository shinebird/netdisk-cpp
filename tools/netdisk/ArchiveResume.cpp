#include "ArchiveResume.hpp"
#include "netdisk-cpp/client/ArchivePreflight.hpp"
#include "netdisk-cpp/repository/generic/Repository.hpp"
#include "netdisk-cpp/service/generic/transfer/ArchiveResume.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadService.hpp"
#include "netdisk-cpp/service/generic/transfer/UploadSource.hpp"

#include <iostream>

#include <boost/cobalt.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>

#include <openssl/rand.h>
namespace netdisk::tools
{
    namespace tx = service::transfer;
    namespace po = boost::program_options;
    namespace json = boost::json;
    namespace
    {
        auto newId() -> std::string
        {
            std::string bytes(16, 0);
            if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()), 16) != 1)
                throw std::runtime_error("Cannot allocate archive ID");
            return tx::hex(bytes);
        }
        auto recipe(const po::variables_map& vm, bool upload) -> std::string
        {

            const auto origin = boost::urls::parse_uri(vm.at("server").as<std::string>());
            if (!origin || origin->scheme_id() != boost::urls::scheme::https ||
                origin->host().empty() || origin->has_userinfo() || origin->has_query() ||
                origin->has_fragment() ||
                (!origin->encoded_path().empty() && origin->encoded_path() != "/"))
                throw std::invalid_argument("Expected https://host[:port]");
            json::object rec;
            for (auto key : {"server", "username", "method", "codec", "on-conflict", "destination",
                             "relative-to", "protocol", "proxy-type", "limit-rate"})
            {
                if (!vm.count(key))
                    continue;
                auto value = vm.at(key).as<std::string>();
                if ((!upload && std::string_view(key) == "destination") ||
                    (upload && std::string_view(key) == "relative-to"))
                    value = tx::pathText(std::filesystem::absolute(tx::localPath(value)));
                rec[key] = value;
            }
            for (auto key : {"confirmed", "extract", "delta", "incremental"})
                if (vm.count(key))
                    rec[key] = true;
            for (auto key : {"grpc-port", "tls-hello-record-bytes"})
                if (vm.count(key))
                    rec[key] = std::to_string(vm.at(key).as<unsigned>());
            if (vm.count("level"))
                rec["level"] = std::to_string(vm.at("level").as<int>());
            json::array sources;
            for (auto& s : vm.at("source").as<std::vector<std::string>>())
                sources.emplace_back(
                    upload ? tx::pathText(std::filesystem::absolute(tx::localPath(s))) : s);
            rec["source"] = std::move(sources);
            return json::serialize(rec);
        }
        void restore(const repository::ArchiveResumeRecord& row,
                     const po::options_description& desc, po::variables_map& vm)
        {
            auto rec = json::parse(row.recipe_).as_object();
            std::vector<std::string> args = {"--resume-mode=required"};
            for (auto& [key, v] : rec)
            {
                std::string name(key);
                if (name == "proxy-type")
                {
                    if (!vm.count(name) || vm.at(name).as<std::string>() != v.as_string())
                        throw std::invalid_argument(
                            "Supply the original proxy type and connection settings");
                    continue;
                }
                if (name == "server" || name == "username")
                {
                    if (vm.count(name) && vm.at(name).as<std::string>() == v.as_string())
                        continue;
                }
                if ((name == "limit-rate" || name == "protocol" || name == "grpc-port" ||
                     name == "tls-hello-record-bytes") &&
                    vm.count(name))
                    continue;
                if (vm.count(name) && name == "extract")
                    continue;
                if (vm.count(name))
                    throw std::invalid_argument("Cannot replace saved archive settings");
                if (name == "source")
                {
                    for (auto& s : v.as_array())
                        args.emplace_back("--source=" + std::string(s.as_string()));
                }
                else if (v.is_bool())
                    args.emplace_back("--" + name);
                else
                    args.emplace_back("--" + name + "=" + std::string(v.as_string()));
            }
            vm.erase("task");
            po::store(po::command_line_parser(args).options(desc).run(), vm);
            po::notify(vm);
        }
        void print(const tx::IncrementalFrame& f)
        {
            json::object out{
                {         "task",                      f.resume_id_},
                {     "resumeId",                      f.resume_id_},
                {        "state",                   f.resume_state_},
                {"retainedFiles",                 f.retained_files_},
                {"retainedBytes", std::to_string(f.retained_bytes_)},
                {   "generation",                     f.generation_},
                {  "expiresAtMs",                  f.expires_at_ms_}
            };
            if (!f.receipt_id_.empty())
                out["receiptId"] = f.receipt_id_;
            std::cout << json::serialize(out) << '\n';
        }
    } // namespace
    auto ArchiveResume::load(client::ClientOptions& opt, bool upload, std::string& command,
                             std::string& task, const po::options_description& desc,
                             po::variables_map& vm) -> bool
    {
        if (!vm.count("archive") || vm.count("help"))
            return false;
        upload_ = upload;
        preview_ = vm.count("preflight") != 0;
        std::string role = upload ? "upload" : "download";
        fresh_ = command == role;
        if (fresh_ &&
            (!vm.count("resume-mode") || vm.at("resume-mode").as<std::string>() != "required"))
            return false;
        if (!fresh_ && command != "list" && command != "resume" && command != "abort" &&
            command != "status" && command != "pause")
            return false;
        if (vm.count("preserve-links") || vm.count("link-fallback") || vm.count("sha256") ||
            vm.count("name") || vm.count("upload-id") || vm.count("receipt-id") ||
            vm.count("compare-content"))
            throw std::invalid_argument("Incompatible archive recovery options");
        if (!upload && command == "pause")
            throw std::invalid_argument("Use Ctrl+C in the download process to pause extraction");

        if (!fresh_ && command != "list" && vm.count("resume-mode"))
            throw std::invalid_argument("Cannot change saved resume mode");
        if (fresh_ && vm.count("task"))
            throw std::invalid_argument("New archive cannot specify --task");
        if (!fresh_ && command != "list")
            tx::validateResumeId(task);
        if (command == "list" && !std::filesystem::exists(opt.state_dir_ / "downloads.db"))
            return true;
        auto store = fresh_ && preview_ ? repository::memoryArchiveStore()
                                        : repository::openArchiveStore(opt.state_dir_);
        opt.archive_store_ = store;
        if (command == "list")
        {
            for (auto& r : (*store)->list())
                if (r.key_.role_ == role && repository::retainedSession(r))
                {
                    auto rec = json::parse(r.recipe_).as_object();
                    std::cout << json::serialize(json::object{
                                     {       "task",            r.key_.id_},
                                     {      "state",              r.state_},
                                     {     "server",      rec.at("server")},
                                     {   "username",    rec.at("username")},
                                     {"destination", rec.at("destination")}
                    })
                              << '\n';
                }
            return true;
        }
        opt.resume_id_ = fresh_ ? newId() : task;
        opt.recovering_ = !fresh_;
        row_.key_ = {0, opt.resume_id_, role};
        if (!preview_ && command != "status" && command != "pause")
            lock_ = std::make_unique<tx::DownloadJournal>(opt.state_dir_, opt.resume_id_);
        if (!fresh_)
        {
            auto r = (*store)->find(row_.key_);
            if (!r)
                throw std::invalid_argument("Unknown archive task");
            row_ = *r;
            if (command == "status" || command == "abort" || command == "pause")
                action_ = "resume/" + command;
            if (!action_.empty() && preview_)
                throw std::invalid_argument("Only resume supports --preflight");
            if (action_.empty() && !repository::retainedSession(row_))
                throw std::invalid_argument("Archive task already finished");
            if (!upload && lock_)
                tx::recoverLocal(store, {0, opt.resume_id_, "receiver"});
            if (!upload && !action_.empty())
            {
                tx::IncrementalFrame f;
                f.resume_id_ = opt.resume_id_;
                auto out = tx::resumeControl(store, 0, action_, f);
                if (action_ == "resume/abort" && out.resume_state_ == "NOT_FOUND")
                    out.resume_state_ = "ABORTED";
                if (lock_ && (out.resume_state_ == "ABORTED" || out.resume_state_ == "COMMITTED"))
                {
                    row_.state_ = out.resume_state_;
                    (*store)->save(row_, {}, false);
                }
                print(out);
                return true;
            }
            restore(row_, desc, vm);
            command = role;
            task.clear();
        }
        return false;
    }
    void ArchiveResume::configure(client::ClientOptions& options,
                                  utils::compression::ArchiveConflictPolicy& conflict,
                                  std::string& method, bool& incremental)
    {
        if (options.resume_id_.empty())
            return;
        using enum utils::compression::ArchiveConflictPolicy;
        if (method.empty())
            method = "zstd";
        if (conflict == skip)
            throw std::invalid_argument("Use skip-identical for archive resume");
        options.resume_policy_ = conflict == error       ? "error"
                                 : conflict == overwrite ? "overwrite"
                                                         : "compare";
        if (conflict == error)
            conflict = skip_identical;
        if (conflict == overwrite)
            conflict = overwrite_if_different;
        incremental = true;
    }
    auto ArchiveResume::start(client::ClientOptions& opt, TransferRuntime& runtime,
                              const po::variables_map& vm) -> std::optional<int>
    {
        if (opt.resume_id_.empty() || preview_)
            return {};
        if (!fresh_ && action_.empty() && opt.limit_)
        {
            auto rec = json::parse(row_.recipe_).as_object();
            rec["limit-rate"] = std::to_string(*opt.limit_);
            row_.recipe_ = json::serialize(rec);
            (*opt.archive_store_)->save(row_, {}, false);
        }
        if (fresh_)
        {
            row_.recipe_ = recipe(vm, upload_);
            row_.state_ = "PENDING";
            row_.expires_ = tx::resumeExpiry();
            (*opt.archive_store_)->save(row_, {}, false);
        }
        std::cerr << "Archive task: " << opt.resume_id_ << '\n';
        if (action_.empty())
            return {};
        auto secret = password(vm.count("password-stdin") != 0);
        readProxyPassword(opt, vm.count("password-stdin") != 0);
        tx::IncrementalFrame result;
        auto run = [&]() -> boost::cobalt::task<void>
        { result = co_await client::archiveControl(opt, std::move(secret), action_); };
        auto rc = runtime.run(run());
        if (!rc)
        {
            if (action_ == "resume/abort" && result.resume_state_ == "NOT_FOUND")
                result.resume_state_ = "ABORTED";
            if (result.resume_state_ == "ABORTED" || result.resume_state_ == "COMMITTED")
            {
                row_.state_ = result.resume_state_;
                (*opt.archive_store_)->save(row_, {}, false);
            }
            print(result);
        }
        return rc;
    }
    auto ArchiveResume::finish(client::ClientOptions& opt, int result) -> int
    {
        if (!opt.resume_id_.empty() && !preview_ && result == 0)
        {
            row_.state_ = "COMMITTED";
            (*opt.archive_store_)->save(row_, {}, false);
        }
        return result;
    }
} // namespace netdisk::tools
