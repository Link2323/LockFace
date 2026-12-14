add_executable(FaceGainTuneTest face_gain_tune_test.cpp
    ${CMAKE_SOURCE_DIR}/src/console/camera_calibration.cpp)
target_include_directories(FaceGainTuneTest PRIVATE ${CMAKE_SOURCE_DIR}/src/vision)
target_link_libraries(FaceGainTuneTest PRIVATE facelogin_camera facelogin_common facelogin_tune_state onnxruntime::onnxruntime)
