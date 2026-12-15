idf_component_register(SRCS "peer.c" PRIV_REQUIRES probe PRIV_INCLUDE_DIRS "../../../components/probe")

if(PEER_EXTENDED)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PEER_EXTENDED)
endif()
