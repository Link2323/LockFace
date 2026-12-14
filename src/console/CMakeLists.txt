# Assemble a single embedded page without runtime asset dependencies.
# Concatenation order IS the script's dependency order (i18n.js first,
# app_main.js last: top-level wiring references earlier files' functions);
# tests/enrollment_ui/capture_flow_test.cjs parses this list at run time.
set(ENROLLMENT_WEB_DIR "${CMAKE_SOURCE_DIR}/web")
set(ENROLLMENT_JS_SOURCES
    js/i18n.js
    js/capture_flow.js
    js/ui_common.js
    js/custom_select.js
    js/preview.js
    js/capture_ui.js
    js/navigation.js
    js/consent.js
    js/settings.js
    js/faces.js
    js/account_refresh.js
    js/enroll_save.js
    js/logs.js
    js/theme.js
    js/app_main.js)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${ENROLLMENT_WEB_DIR}/styles.css")
foreach(js IN LISTS ENROLLMENT_JS_SOURCES)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${ENROLLMENT_WEB_DIR}/${js}")
endforeach()
file(READ "${ENROLLMENT_WEB_DIR}/styles.css" ENROLLMENT_CSS)
foreach(locale IN ITEMS zh-CN en)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ENROLLMENT_WEB_DIR}/locales/${locale}.json")
    file(READ "${ENROLLMENT_WEB_DIR}/locales/${locale}.json" ENROLLMENT_LOCALE_${locale})
endforeach()
set(ENROLLMENT_JS "var LF_MESSAGES = {\"zh-CN\": ${ENROLLMENT_LOCALE_zh-CN}, \"en\": ${ENROLLMENT_LOCALE_en}};\n")
foreach(js IN LISTS ENROLLMENT_JS_SOURCES)
    file(READ "${ENROLLMENT_WEB_DIR}/${js}" ENROLLMENT_JS_CHUNK)
    string(APPEND ENROLLMENT_JS "${ENROLLMENT_JS_CHUNK}\n")
endforeach()
configure_file("${ENROLLMENT_WEB_DIR}/index.html.in" ${CMAKE_CURRENT_BINARY_DIR}/index.html @ONLY)
# RC inputs must change with the page even when MSBuild file tracking is disabled.
file(SHA256 "${CMAKE_CURRENT_BINARY_DIR}/index.html" ENROLLMENT_PAGE_SHA256)
configure_file(resource.rc.in ${CMAKE_CURRENT_BINARY_DIR}/resource.rc @ONLY)

add_library(facelogin_enrollment_support STATIC
    session_identity.cpp
    service_client.cpp
    log_viewer.cpp
    enrollment_accounts.cpp
    privacy_withdrawal.cpp
)
target_link_libraries(facelogin_enrollment_support
    PUBLIC facelogin_common facelogin_enrollment_protocol)
target_include_directories(facelogin_enrollment_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(LockFaceConsole
    main.cpp
    WebviewHost.cpp
    EnrollmentWizard.cpp
    camera_calibration.cpp
    preview_exposure.cpp
    preview_frame_encoder.cpp
    enrollment_capture.cpp
    enrollment_templates.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/resource.rc
)
facelogin_add_version_rc(LockFaceConsole VFT_APP
    "LockFace enrollment console" LockFaceConsole.exe)
configure_file(version.h.in ${CMAKE_CURRENT_BINARY_DIR}/version.h @ONLY)
target_include_directories(LockFaceConsole PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

target_link_libraries(LockFaceConsole PRIVATE
    facelogin_enrollment_support
    facelogin_camera
    facelogin_inference
    comctl32
    advapi32
    ole32
    gdi32
    crypt32
    windowscodecs
    netapi32
    dwmapi
)

target_include_directories(LockFaceConsole PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/third_party/webview2/include
)

# WebView2LoaderStatic.lib is gitignored (*.lib) and not committed, so a
# fresh clone would fail at link time with LNK1181. Fail at configure time
# with an actionable restore command instead.
set(WEBVIEW2_LOADER_STATIC_LIB
    ${CMAKE_SOURCE_DIR}/third_party/webview2/lib/WebView2LoaderStatic.lib)
if(NOT EXISTS "${WEBVIEW2_LOADER_STATIC_LIB}")
    message(FATAL_ERROR
        "WebView2LoaderStatic.lib is missing (restore once from NuGet):
"
        "  powershell -ExecutionPolicy Bypass -File "
        "${CMAKE_SOURCE_DIR}/scripts/dev/restore_webview2.ps1")
endif()

# Link WebView2 loader static library
target_link_libraries(LockFaceConsole PRIVATE
    ${WEBVIEW2_LOADER_STATIC_LIB}
)

# WebView2Loader is statically linked (WebView2LoaderStatic.lib) — no DLL needed

set_target_properties(LockFaceConsole PROPERTIES
    WIN32_EXECUTABLE TRUE
)

# Embed DPI-aware manifest for sharp text on high-DPI displays
target_sources(LockFaceConsole PRIVATE LockFaceEnrollment.manifest)
set_source_files_properties(LockFaceEnrollment.manifest PROPERTIES
    VS_TOOL_OVERRIDE "manifest"
    HEADER_FILE_ONLY TRUE
)

# Custom output directory
set_target_properties(LockFaceConsole PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources"
)

# assets/models is the sole source for every runtime ONNX model. Generate the
# installer's ignored packaging copies whenever the enrollment console builds;
# exact go:embed patterns make an incomplete model set a hard build failure.
add_custom_command(TARGET LockFaceConsole POST_BUILD
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File
            "${CMAKE_SOURCE_DIR}/scripts/licenses/stage_licenses.ps1"
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources/models"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/assets/models/det_10g_gnkps.onnx"
            "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources/models/det_10g_gnkps.onnx"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/assets/models/face_recognition_sface_2021dec.onnx"
            "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources/models/face_recognition_sface_2021dec.onnx"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/assets/models/MiniFASNetV2.onnx"
            "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources/models/MiniFASNetV2.onnx"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/assets/models/MiniFASNetV1SE.onnx"
            "${CMAKE_SOURCE_DIR}/installer/LockFaceSetup/resources/models/MiniFASNetV1SE.onnx"
    COMMENT "Staging license documents and canonical runtime models"
)
