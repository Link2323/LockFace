# Development-only learner test: pose-based update-target selection and the
# gate chain (docs/contracts/users-dat.md#learning).
add_executable(TemplateLearnerTest
    template_learner_test.cpp
    ${CMAKE_SOURCE_DIR}/src/service/template_learner.cpp
)

target_link_libraries(TemplateLearnerTest PRIVATE
    facelogin_common
)

target_include_directories(TemplateLearnerTest PRIVATE
    ${CMAKE_SOURCE_DIR}/src/service
)
