idf_component_register(
    SRCS "mos_web.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "../../../services/net"
    REQUIRES net reader
)