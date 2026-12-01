# unittest_fsio_attr_oracle:  the FSIO attribute oracle against the
# design's attribute tables;  gtest only, no Ceph library, as the oracle
# itself depends on none (fsio_attr_oracle.h)
add_executable(unittest_fsio_attr_oracle
  test_fsio_attr_oracle.cc
  fsio_attr_oracle.cc)
add_ceph_unittest(unittest_fsio_attr_oracle)
target_link_libraries(unittest_fsio_attr_oracle ${UNITTEST_LIBS})
