add_library(fab_proto STATIC fab/fab.proto)
target_link_libraries(fab_proto PUBLIC gRPC::grpc++ protobuf::libprotobuf)
target_include_directories(fab_proto PUBLIC ${CMAKE_CURRENT_BINARY_DIR})

protobuf_generate(
        TARGET fab_proto LANGUAGE cpp
        IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}
)

protobuf_generate(
        TARGET fab_proto LANGUAGE grpc
        GENERATE_EXTENSIONS .grpc.pb.h .grpc.pb.cc
        PLUGIN "protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>"
        IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}
)
