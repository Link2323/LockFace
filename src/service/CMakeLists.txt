add_library(facelogin_repository STATIC
    credential_repository.cpp
    enrollment_manager.cpp
    template_learner.cpp
)
target_link_libraries(facelogin_repository PUBLIC facelogin_credential_store facelogin_enrollment_protocol)
target_include_directories(facelogin_repository PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_library(facelogin_service_requests STATIC
    authentication_coordinator.cpp
    request_dispatcher.cpp
    authentication_residency.cpp
    auth_worker_client.cpp
    auth_worker_protocol.cpp
    pipe_server.cpp
)
target_link_libraries(facelogin_service_requests PUBLIC facelogin_repository onnxruntime::onnxruntime)

add_executable(LockFaceService
    main.cpp
    FaceService.cpp
    auth_pipeline.cpp
    auth_frame_preparation.cpp
    auth_frame_stream.cpp
    auth_worker.cpp
    performance_affinity.cpp
)

facelogin_add_version_rc(LockFaceService VFT_APP
    "LockFace authentication service" LockFaceService.exe)

target_link_libraries(LockFaceService PRIVATE
    facelogin_camera
    facelogin_inference
    facelogin_service_requests
    advapi32
    ole32
)

target_include_directories(LockFaceService PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
