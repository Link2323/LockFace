add_executable(CameraControlProbe EXCLUDE_FROM_ALL camera_control_probe.cpp)
target_link_libraries(CameraControlProbe PRIVATE facelogin_camera facelogin_inference)

add_executable(CameraCalibrationProbe EXCLUDE_FROM_ALL
    camera_calibration_probe.cpp
    ${CMAKE_SOURCE_DIR}/src/console/preview_exposure.cpp
    ${CMAKE_SOURCE_DIR}/src/console/camera_calibration.cpp)
target_include_directories(CameraCalibrationProbe PRIVATE ${CMAKE_SOURCE_DIR}/src/console)
target_link_libraries(CameraCalibrationProbe PRIVATE facelogin_camera facelogin_inference)

# Development-only DirectShow lifecycle probe. This target is never shipped.
add_executable(CameraLifecycleTest
    camera_lifecycle.cpp
)

target_link_libraries(CameraLifecycleTest PRIVATE
    facelogin_camera
    psapi
)

add_executable(ExposureResponseProbe exposure_response_probe.cpp)
target_link_libraries(ExposureResponseProbe PRIVATE facelogin_camera)
set_target_properties(ExposureResponseProbe PROPERTIES
    EXCLUDE_FROM_ALL TRUE
)
