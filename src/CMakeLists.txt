include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/git_sync_sources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/webdav_sources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/sync_http_sources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/jianguoyun_sources.cmake)

set(VXCORE_PUBLIC_HEADERS
    ${PROJECT_SOURCE_DIR}/include/vxcore/vxcore.h
    ${PROJECT_SOURCE_DIR}/include/vxcore/vxcore_types.h
    ${PROJECT_SOURCE_DIR}/include/vxcore/vxcore_results.h
    ${PROJECT_SOURCE_DIR}/include/vxcore/vxcore_log.h
    ${PROJECT_SOURCE_DIR}/include/vxcore/notebook_json_keys.h
)

set(VXCORE_SOURCES
    api/vxcore_api.cpp
    api/vxcore_notebook_api.cpp
    api/vxcore_tag_api.cpp
    api/vxcore_folder_api.cpp
    api/vxcore_node_api.cpp
    api/vxcore_note_link_api.cpp
    api/vxcore_search_api.cpp
    api/vxcore_filetype_api.cpp
    api/vxcore_workspace_api.cpp
    api/vxcore_buffer_api.cpp
    api/vxcore_template_api.cpp
    api/vxcore_snippet_api.cpp
    api/vxcore_sync_api.cpp
    api/vxcore_activity_api.cpp
    api/vxcore_work_queue_api.cpp
    api/vxcore_event_api.cpp
    api/vxcore_momo_api.cpp
    api/vxcore_todo_api.cpp
    api/handle_manager.cpp
    api/error_handler.cpp
    core/config_manager.cpp
    core/vxcore_config.cpp
    core/filetype_config.cpp
    core/vxcore_session_config.cpp
    core/workspace.cpp
    core/workspace_manager.cpp
    core/buffer.cpp
    core/buffer_manager.cpp
    core/history_manager.cpp
    core/buffer_provider.cpp
    core/standard_buffer_provider.cpp
    core/external_buffer_provider.cpp
    core/memory_buffer_provider.cpp
    core/notebook.cpp
    core/encryptednote.cpp
    core/encryptionkeysource.cpp
    core/bundled_notebook.cpp
    core/raw_notebook.cpp
    core/notebook_manager.cpp
    core/folder.cpp
    core/bundled_folder_manager.cpp
    core/node_transfer.cpp
    core/note_links.cpp
    core/note_link_metadata.cpp
    core/note_link_save.cpp
    core/folder_manager.cpp
    core/raw_folder_manager.cpp
    core/template_manager.cpp
    core/snippet_manager.cpp
    core/datetime_names.cpp
    core/work_queue.cpp
    core/event_manager.cpp
    core/activity_manager.cpp
    core/momo_document.cpp
    core/todo_document.cpp
    db/db_manager.cpp
    db/file_db.cpp
    db/tag_db.cpp
    db/notebook_db.cpp
    db/sqlite_metadata_store.cpp
    db/activity_db.cpp
    search/search_manager.cpp
    search/search_query.cpp
    search/search_file_info.cpp
    search/simple_search_backend.cpp
    sync/sync_types.cpp
    sync/sync_json_keys.cpp
    sync/sync_manager.cpp
    sync/sync_lifecycle.cpp
    sync/sync_provider_retirement.cpp
    sync/sync_encryption_guard.cpp
    sync/sync_backend_registry.cpp
    sync/sync_builtin_backends.cpp
    sync/credential_provider.cpp
    sync/dirty_tracker.cpp
    sync/retry_policy.cpp
    sync/sync_cancellation.cpp
sync/sync_progress_dispatcher.cpp
    ${VXCORE_GIT_SYNC_SOURCES_RELATIVE}
    ${VXCORE_WEBDAV_SOURCES_RELATIVE}
    ${VXCORE_SYNC_HTTP_SOURCES_RELATIVE}
    ${VXCORE_JIANGUOYUN_SOURCES_RELATIVE}
    utils/utils.cpp
    utils/string_utils.cpp
    utils/base64.cpp
    utils/logger.cpp
    utils/file_utils.cpp
    platform/path_provider.cpp
    core/content_processor/markdown_handler.cpp
    core/content_processor/content_processor.cpp
    core/content_processor/asset_utils.cpp
)

list(APPEND VXCORE_SOURCES ${VXCORE_BUFFER_SAVE_SOURCES})
if(VXCORE_MOBILE_API_ENABLED)
    list(APPEND VXCORE_SOURCES
        mobile/context_mobile.cpp
        mobile/config_manager_mobile.cpp)
endif()

if(VXCORE_BUILD_SHARED)
    add_library(vxcore SHARED ${VXCORE_SOURCES} ${VXCORE_PUBLIC_HEADERS})
    target_compile_definitions(vxcore PRIVATE VXCORE_BUILD_DLL)
    target_compile_definitions(vxcore PUBLIC VXCORE_SHARED)
else()
    add_library(vxcore STATIC ${VXCORE_SOURCES} ${VXCORE_PUBLIC_HEADERS})
endif()

if(VXCORE_MOBILE_API_ENABLED)
    target_compile_definitions(vxcore PUBLIC VXCORE_MOBILE_API=1)
endif()

target_include_directories(vxcore
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/src
)

target_link_libraries(vxcore PRIVATE nlohmann_json sqlite3 cmark yaml Threads::Threads libgit2package sodium)
target_link_libraries(vxcore PRIVATE vxcore_webdav_curl pugixml::pugixml)
if(NOT WIN32)
    target_link_libraries(vxcore PRIVATE Iconv::Iconv)
endif()
if(APPLE)
    target_link_libraries(vxcore PRIVATE "-framework CoreFoundation")
endif()


if(WIN32)
    target_link_libraries(vxcore PRIVATE shell32)
    target_compile_definitions(vxcore PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

set_target_properties(vxcore PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    PUBLIC_HEADER "${VXCORE_PUBLIC_HEADERS}"
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

if(MSVC)
    target_compile_options(vxcore PRIVATE /W4)
else()
    target_compile_options(vxcore PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(VXCORE_INSTALL)
    install(TARGETS vxcore
        EXPORT vxcore-targets
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/vxcore
    )

    install(EXPORT vxcore-targets
        FILE vxcore-targets.cmake
        NAMESPACE vxcore::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/vxcore
    )
endif()
