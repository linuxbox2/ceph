# unittest_fsio_attr_oracle:  the FSIO attribute oracle against the
# design's attribute tables;  gtest only, no Ceph library, as the oracle
# itself depends on none (fsio_attr_oracle.h)
add_executable(unittest_fsio_attr_oracle
  test_fsio_attr_oracle.cc
  fsio_attr_oracle.cc)
add_ceph_unittest(unittest_fsio_attr_oracle)
target_link_libraries(unittest_fsio_attr_oracle ${UNITTEST_LIBS})

# unittest_fsio_content_oracle:  the FSIO content oracle against the
# design's rules;  gtest only, as the attribute oracle's
add_executable(unittest_fsio_content_oracle
  test_fsio_content_oracle.cc
  fsio_content_oracle.cc)
add_ceph_unittest(unittest_fsio_content_oracle)
target_link_libraries(unittest_fsio_content_oracle ${UNITTEST_LIBS})

# ceph_test_rgw_fsio_live:  the live open2 checker (layer 2), random walks
# over librgw and S3 against a RADOS vstart, checked by the content and
# attribute oracles;  run by fsio_model_runs.rs's live tier
add_executable(ceph_test_rgw_fsio_live
  fsio_live.cc
  fsio_content_oracle.cc
  fsio_attr_oracle.cc)
target_include_directories(ceph_test_rgw_fsio_live
  PUBLIC "${LUA_INCLUDE_DIR}"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw/driver/rados")
target_link_libraries(ceph_test_rgw_fsio_live
  rgw
  librados
  ceph-common
  ${EXTRALIBS}
  ${ALLOC_LIBS})
install(TARGETS ceph_test_rgw_fsio_live DESTINATION ${CMAKE_INSTALL_BINDIR})

# ceph_test_rgw_fsio_live_gateways:  the live checker's stage 2, random
# walks across two gateway processes, checked by the content oracle;  run
# by fsio_validate.rs's live-gateways step
add_executable(ceph_test_rgw_fsio_live_gateways
  fsio_live_gateways.cc
  fsio_content_oracle.cc)
target_include_directories(ceph_test_rgw_fsio_live_gateways
  PUBLIC "${LUA_INCLUDE_DIR}"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw/driver/rados")
target_link_libraries(ceph_test_rgw_fsio_live_gateways
  rgw
  librados
  ceph-common
  ${EXTRALIBS}
  ${ALLOC_LIBS})
install(TARGETS ceph_test_rgw_fsio_live_gateways DESTINATION ${CMAKE_INSTALL_BINDIR})

# ceph_test_rgw_fsio_gateways:  invalidations between two gateways, a
# child process the second (FSIO design 4.4);  run by fsio_validate.rs
add_executable(ceph_test_rgw_fsio_gateways
  fsio_gateways.cc)
target_include_directories(ceph_test_rgw_fsio_gateways
  PUBLIC "${LUA_INCLUDE_DIR}"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw"
  SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/src/rgw/driver/rados")
target_link_libraries(ceph_test_rgw_fsio_gateways
  rgw
  librados
  ceph-common
  GTest::GTest
  ${EXTRALIBS}
  ${ALLOC_LIBS})
install(TARGETS ceph_test_rgw_fsio_gateways DESTINATION ${CMAKE_INSTALL_BINDIR})
