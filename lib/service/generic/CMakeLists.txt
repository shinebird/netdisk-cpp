find_package(Boost CONFIG REQUIRED COMPONENTS cobalt json url)
add_library(NetdiskServiceGeneric STATIC runtime/ServerMonitor.cpp integrity/IntegrityScan.cpp integrity/Integrity.cpp integrity/IntegritySession.cpp
    network/tcp/OutboundConnection.cpp ../http/HttpProxy.cpp files/FileQuery.cpp files/FileSearch.cpp session/SessionService.cpp
    transfer/TransferAdmission.cpp transfer/TransferLimits.cpp transfer/TransferLimiter.cpp transfer/TransferResourceManager.cpp
    transfer/ArchiveReceiptService.cpp transfer/TransferTask.cpp transfer/TransferTaskService.cpp transfer/TaskListObserver.cpp transfer/TaskManagement.cpp transfer/TaskNaming.cpp
    transfer/BatchDownload.cpp transfer/BatchDownloadService.cpp transfer/BatchRestore.cpp
    transfer/ArchiveUploadTask.cpp transfer/ArchiveUpload.cpp transfer/ArchiveExtraction.cpp transfer/ArchiveCommon.cpp transfer/ArchivePreflight.cpp transfer/ContentPreflight.cpp transfer/ArchiveIncremental.cpp transfer/ArchiveResume.cpp transfer/ArchiveDelta.cpp transfer/PreflightIssues.cpp transfer/PreflightSession.cpp transfer/ArchiveTree.cpp transfer/ArchiveDownload.cpp transfer/ArchiveTask.cpp transfer/ArchivePull.cpp transfer/ArchivePush.cpp transfer/DownloadSource.cpp transfer/FileDelta.cpp transfer/TransferEstimate.cpp transfer/DeltaPreflight.cpp transfer/DownloadJournal.cpp
    transfer/DownloadSink.cpp transfer/DownloadTask.cpp transfer/UploadService.cpp transfer/UploadEncoding.cpp
    transfer/UploadSource.cpp transfer/UploadJournal.cpp transfer/UploadTask.cpp)
add_library(Netdisk::Service::Generic ALIAS NetdiskServiceGeneric)
target_include_directories(NetdiskServiceGeneric PUBLIC "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(NetdiskServiceGeneric PUBLIC Netdisk::Core::Work Boost::cobalt
    PRIVATE Netdisk::Data Netdisk::Repository Netdisk::Utils Boost::json Boost::url)
