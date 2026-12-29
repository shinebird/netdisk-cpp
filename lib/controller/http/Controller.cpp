#include "netdisk-cpp/controller/http/Controller.hpp"
#include "netdisk-cpp/controller/http/FileController.hpp"
#include "netdisk-cpp/controller/http/FileQuery.hpp"
#include "netdisk-cpp/controller/http/SockJSController.hpp"
#include "netdisk-cpp/controller/http/StaticFileController.hpp"
#include "netdisk-cpp/controller/http/UserServiceController.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationManager.hpp"
#include "netdisk-cpp/controller/http/security/AuthorizationRules.hpp"
#include "netdisk-cpp/controller/http/security/LoginController.hpp"
#include "netdisk-cpp/controller/http/security/VerifyUserToken.hpp"
#include "netdisk-cpp/core/http/Server.hpp"
#include "netdisk-cpp/service/generic/files/FileSearch.hpp"
#include "netdisk-cpp/service/generic/session/SessionService.hpp"
#include "netdisk-cpp/service/http/ArchiveTickets.hpp"
#include "netdisk-cpp/service/http/BrowserDownload.hpp"

#include <boost/beast/http/verb.hpp>

namespace netdisk::controller::http
{
    void registerAll(core::http::Server& server,
                     const std::shared_ptr<service::http::BatchUploadReceipts>& receipts,
                     SharedDownloads shared)
    {
        using enum boost::beast::http::verb;
        server.addRequestHandler(post, "/service/websocket/ticket", request::transferJson);
        server.addResponseHandler(post, "/service/websocket/ticket", response::websocketTicket);
        server.addRequestHandler(post, "/service/session/logout", security::request::logout,
                                 16U * 1024U);
        server.addResponseHandler(post, "/service/session/logout", security::response::logout);
        server.addRequestHandler(post, "/login", security::request::login);
        server.addResponseHandler(post, "/login", security::response::login);

        server.addRequestHandler(get, "/", request::mainPage);
        server.addResponseHandler(get, "/", response::mainPage);
        server.addRequestHandler(get, "/user/index", request::indexPage);
        server.addResponseHandler(get, "/user/index", response::indexPage);
        server.addRequestHandler(get, "/user/login", request::login);
        server.addResponseHandler(get, "/user/login", response::login);
        server.addRequestHandler(get, "/user/transferTasks", request::indexPage);
        server.addResponseHandler(get, "/user/transferTasks", response::transferTasksPage);
        server.addRequestHandler(get, "/user/files", request::filePanel);
        server.addResponseHandler(get, "/user/files", response::filePanel);
        server.addRequestHandler(get, "/user/downloadAndExtract", request::downloadAndExtractPage);
        server.addResponseHandler(get, "/user/downloadAndExtract",
                                  response::downloadAndExtractPage);
        server.addRequestHandler(get, "/user/batchUploadFiles", request::batchUploadFilesPage);
        server.addResponseHandler(get, "/user/batchUploadFiles", response::batchUploadFilesPage);

        server.getConfig().searches_ = std::make_shared<service::files::SearchBudget>();
        for (const auto route : {"/service/file/archive/resume/open",
                                 "/service/file/archive/resume/prepare",
                                 "/service/file/archive/resume/status",
                                 "/service/file/archive/resume/checkpoints",
                                 "/service/file/archive/resume/pause",
                                 "/service/file/archive/resume/abort",
                                 "/service/file/archive/resume/preflight",
                                 "/service/file/archive/incremental/preflight/open",
                                 "/service/file/archive/incremental/preflight/finish",
                                 "/service/file/archive/incremental/open",
                                 "/service/file/archive/incremental/step",
                                 "/service/file/archive/incremental/seal",
                                 "/service/file/archive/incremental/status",
                                 "/service/file/archive/incremental/cancel",
                                 "/service/file/archive/preflight/open",
                                 "/service/file/archive/preflight/status",
                                 "/service/file/archive/preflight/select",
                                 "/service/file/archive/preflight/cancel",
                                 "/service/file/archive/preflight/source",
                                 "/service/file/archive/preflight/destination"})
        {
            server.addRequestHandler(post, route, request::transferJson, 1024U * 1024U);
            server.addResponseHandler(post, route, response::archivePreflight);
        }
        for (const auto route : {"/service/file/verify/open", "/service/file/verify/status",
                                 "/service/file/verify/cancel", "/service/file/verify/run",
                                 "/service/file/verify/scan", "/service/file/verify/digests"})
        {
            server.addRequestHandler(post, route, request::transferJson, 1024U * 1024U);
            server.addResponseHandler(post, route, response::integrityVerification);
        }
        server.addRequestHandler(post, "/service/file/search", request::transferJson, 256U * 1024U);
        server.addResponseHandler(post, "/service/file/search", response::fileSearch);
        server.addRequestHandler(post, "/service/file/list", request::transferJson, 256U * 1024U);
        server.addResponseHandler(post, "/service/file/list", response::fileListing());
        server.addRequestHandler(post, "/service/file/info", request::transferJson, 256U * 1024U);
        server.addResponseHandler(post, "/service/file/info", response::fileInfo);
        server.addRequestHandler(post, "/service/file/listFiles", request::getShareableFiles);
        server.addResponseHandler(post, "/service/file/listFiles", response::getShareableFiles);
        server.addRequestHandler(post, "/service/file/checkFileExists", request::checkFileExists);
        server.addResponseHandler(post, "/service/file/checkFileExists", response::checkFileExists);
        for (const auto route :
             {"/service/file/batchDownload/create", "/service/file/batchDownload/list",
              "/service/file/batchDownload/revoke"})
        {
            server.addRequestHandler(post, route, request::batchLinks, 256U * 1024U);
            server.addResponseHandler(post, route, response::batchLinks);
        }
        for (auto method : {get, head})
        {
            server.addRequestHandler(method, "/service/file/batchDownload/item/{name}",
                                     request::batchItem, 0);
            server.addResponseHandler(method, "/service/file/batchDownload/item/{name}",
                                      response::batchItem);
        }
        server.addRequestHandler(get, "/service/file/batchDownload", request::batchDownloadFile);
        server.addResponseHandler(get, "/service/file/batchDownload", response::batchDownloadFile);
        server.addRequestHandler(get, "/service/file/batchDownload/zip", request::batchDownloadZip);
        server.addResponseHandler(get, "/service/file/batchDownload/zip", response::download);
        server.addRequestHandler(get, "/service/preview/fileIcon", request::fileIcon);
        server.addResponseHandler(get, "/service/preview/fileIcon", response::fileIcon);
        server.addRequestHandler(post, "/service/preview/fileIcon", request::transferJson,
                                 256U * 1024U);
        server.addResponseHandler(post, "/service/preview/fileIcon", response::fileIcon);
        server.addRequestHandler(get, "/service/server/status", request::capabilities);
        server.addResponseHandler(get, "/service/server/status", response::serverStatus);
        server.addRequestHandler(get, "/service/capabilities", request::capabilities);
        server.addResponseHandler(get, "/service/capabilities", response::capabilities);
        server.addRequestHandler(get, "/service/file/download", request::download);
        server.addResponseHandler(get, "/service/file/download", response::download);
        server.addRequestHandler(post, "/service/file/download/delta/plan", request::deltaDownload,
                                 2400U * 1024U, true);
        server.addResponseHandler(post, "/service/file/download/delta/plan",
                                  response::deltaDownload);
        server.addRequestHandler(post, "/service/file/download/archive", request::transferJson,
                                 service::http::ArchiveTickets::request_limit);
        server.addResponseHandler(post, "/service/file/download/archive",
                                  response::downloadArchive);
        const auto files =
            shared.files_ ? std::move(shared.files_)
                          : std::make_shared<service::http::FileDownloads>(
                                server.getExecutor(), server.getConfig().workers().drainToken());
        server.addRequestHandler(post, security::file_prepare, request::browserDownload,
                                 256U * 1024U);
        server.addResponseHandler(post, security::file_prepare, response::browserFile(files, true));
        constexpr auto save = "/service/file/download/save/{id}";
        server.addRequestHandler(get, save, request::saveFile, 0);
        server.addResponseHandler(get, save, response::browserFile(files, false));
        const auto tickets =
            shared.tickets_ ? std::move(shared.tickets_)
                            : std::make_shared<service::http::ArchiveTickets>(
                                  server.getExecutor(), server.getConfig().workers().drainToken());
        if (auto* sessions = server.getConfig().sessions_)
            sessions->onRevoke(
                [files, tickets](std::int64_t owner, std::string_view digest)
                {
                    files->revokeSession(owner, digest);
                    tickets->revokeSession(owner, digest);
                });
        server.addRequestHandler(post, security::archive_prepare, request::browserDownload,
                                 service::http::ArchiveTickets::request_limit);
        server.addResponseHandler(post, security::archive_prepare,
                                  response::browserArchive(tickets, true));
        server.addRequestHandler(post, security::archive_save, request::browserDownload, 0);
        server.addResponseHandler(post, security::archive_save,
                                  response::browserArchive(tickets, false));
        for (const auto route :
             {"/service/file/uploads/begin", "/service/file/uploads/status",
              "/service/file/uploads/list", "/service/file/uploads/commit",
              "/service/file/uploads/abort", "/service/file/uploads/delta/preflight",
              "/service/file/uploads/delta/preflight/signatures",
              "/service/file/uploads/delta/signatures"})
        {
            server.addRequestHandler(post, route, request::transferJson, 64U * 1024U);
            server.addResponseHandler(post, route, response::resumableUpload);
        }
        server.addRequestHandler(post, "/service/file/uploads/write", request::writeUpload,
                                 std::nullopt, true);
        server.addResponseHandler(post, "/service/file/uploads/write", response::resumableUpload);
        server.addRequestHandler(post, "/service/file/uploads/delta/write", request::writeUpload,
                                 std::nullopt, true);
        server.addResponseHandler(post, "/service/file/uploads/delta/write",
                                  response::resumableUpload);
        server.addRequestHandler(post, "/service/file/upload", request::upload, std::nullopt, true);
        server.addResponseHandler(post, "/service/file/upload", response::upload);
        server.addRequestHandler(post, "/service/file/upload/archive", request::uploadArchive,
                                 std::nullopt, true);
        server.addRequestHandler(post, "/service/file/upload/archive/receipt",
                                 request::transferJson, 4096);
        server.addResponseHandler(post, "/service/file/upload/archive/receipt",
                                  response::archiveReceipt);
        server.addResponseHandler(post, "/service/file/upload/archive", response::uploadArchive);
        server.addRequestHandler(post, "/service/file/batchUploadFiles",
                                 std::bind_front(request::batchUploadFiles, receipts), std::nullopt,
                                 true);
        server.addResponseHandler(post, "/service/file/batchUploadFiles",
                                  response::batchUploadFiles);
        for (const auto route :
             {"/service/transfer/preflight/upload", "/service/transfer/preflight/extract",
              "/service/transfer/extract", "/service/transfer/upload", "/service/transfer/list",
              "/service/transfer/status", "/service/transfer/stop", "/service/transfer/verify",
              "/service/transfer/limited/upload", "/service/transfer/limited/extract",
              "/service/transfer/limit", "/service/transfer/manage", "/service/transfer/rename"})
        {
            server.addRequestHandler(post, route, request::transferJson, 1024U * 1024U);
            server.addResponseHandler(post, route, response::transferTask);
        }
        server.addRequestHandler(post, "/service/util/loginUploadPeer", request::transferJson);
        server.addResponseHandler(post, "/service/util/loginUploadPeer", response::loginUploadPeer);
        server.addRequestHandler(post, "/service/util/batchUploadFiles", request::transferJson);
        server.addResponseHandler(post, "/service/util/batchUploadFiles",
                                  response::sendBatchUpload);
        server.addRequestHandler(post, "/service/util/downloadAndExtract", request::transferJson);
        server.addResponseHandler(post, "/service/util/downloadAndExtract",
                                  response::downloadAndExtract);
        server.addRequestHandler(post, "/service/util/stopTransfer", request::transferJson);
        server.addResponseHandler(post, "/service/util/stopTransfer", response::stopTransfer);
        server.addResponseHandler(get, "/webSocket/downloadAndExtract/info", response::sockjsInfo);
        server.addResponseHandler(get, "/webSocket/batchUploadFiles/info", response::sockjsInfo);

        server.addStaticFileRequestHandler("/user/{path+}", request::staticFile);
        server.addStaticFileResponseHandler("/user/{path+}", response::staticFile);

        core::http::config::CORSRegistration cors_registration;
        cors_registration.setAllowHeaders(boost::beast::http::field::unknown);
        cors_registration.setAllowMethods(get, post, delete_, put, options);
        cors_registration.setAllowOrigin("*");
        constexpr std::uint64_t cors_max_age_seconds = 3600;
        cors_registration.setMaxAge(cors_max_age_seconds);
        server.getConfig().getCORS().addMapping("/{path+}", std::move(cors_registration));

        auto* authorization_manager = server.getConfig().getAuthorizationManager();
        authorization_manager->addAuthorizationHandler(head,
                                                       "/service/file/batchDownload/item/{name}",
                                                       security::authorization_rules::serviceGet);
        authorization_manager->addAuthorizationHandler(get, "/service/{path+}",
                                                       security::authorization_rules::serviceGet);
        authorization_manager->addAuthorizationHandler(post, "/service/{path+}",
                                                       security::authorization_rules::servicePost);
        for (const auto pattern :
             {"/webSocket/transferTasks/websocket", "/webSocket/downloadAndExtract/websocket",
              "/webSocket/downloadAndExtract/{server}/{session}/websocket",
              "/webSocket/batchUploadFiles/websocket",
              "/webSocket/batchUploadFiles/{server}/{session}/websocket",
              "/webSocket/batchUploadFiles/receivedFiles"})
            authorization_manager->addAuthorizationHandler(
                get, pattern, security::authorization_rules::serviceGet);
        server.setAuthorizationHandler(security::verifyUserToken);
    }
} // namespace netdisk::controller::http
