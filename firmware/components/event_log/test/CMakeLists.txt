idf_component_register(
    SRCS "test_log_record.c" "test_log_ring.c" "test_log_proto.c"
    REQUIRES unity event_log
)
