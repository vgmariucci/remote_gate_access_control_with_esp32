# Pure C99 throughout. The record format, the ring and the wire format
# all work on byte images and an injected MAC function, so they build
# and test identically on the host and on the target - no linux/else
# split is needed yet.
#
# The upload transport will need one, as tg_client has: HTTPS and NVS
# do not exist on the host.
idf_component_register(
    SRCS "log_record.c" "log_ring.c" "log_proto.c"
    INCLUDE_DIRS "include"
)
