# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.

file(GLOB_RECURSE UCM_POSIX_STORE_CC_SOURCE_FILES "./cc/*.cc")
list(FILTER UCM_POSIX_STORE_CC_SOURCE_FILES EXCLUDE REGEX "/cc/gcd/")
add_library(posixstore SHARED ${UCM_POSIX_STORE_CC_SOURCE_FILES})
target_include_directories(posixstore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cc)
target_link_libraries(posixstore PUBLIC storeintf infra_logger metrics)
set_target_properties(posixstore PROPERTIES
    INSTALL_RPATH "$ORIGIN/../../shared/metrics"
)
if(BUILD_UNIT_TESTS)
    target_compile_definitions(posixstore PUBLIC UCM_ENABLE_TEST_HOOKS)
endif()

file(RELATIVE_PATH INSTALL_REL_PATH ${UCM_ROOT_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
install(TARGETS posixstore LIBRARY DESTINATION ${INSTALL_REL_PATH} COMPONENT ucm)

add_library(posixgc_core STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/cc/gcd/gc_daemon.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/cc/gcd/gc_launch_config.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/cc/gcd/gc_metrics_server.cc
)
target_include_directories(posixgc_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cc/gcd)
target_link_libraries(posixgc_core PUBLIC posixstore infra_logger metrics)

add_executable(ucm-gc ${CMAKE_CURRENT_SOURCE_DIR}/cc/gcd/main.cc)
target_link_libraries(ucm-gc PRIVATE posixgc_core)
set_target_properties(ucm-gc PROPERTIES
    INSTALL_RPATH "$ORIGIN/../${INSTALL_REL_PATH};$ORIGIN/../ucm/shared/metrics"
)
install(TARGETS ucm-gc RUNTIME DESTINATION bin COMPONENT ucm)
