/**
 * @file
 * @brief Verifies that the vendored gRPC and Protobuf toolchain links and runs.
 *
 * This focused smoke test creates representative generated/runtime objects so dependency packaging failures are caught
 * independently of Centurion's service implementations.
 */

// gRPC vendor build-smoke (task 5289, ADR-0032).
//
// This asserts only that the vendored gRPC C++ runtime, the grpc_cpp_plugin
// code generator, and the reused Protobuf all compile and link together. It is
// deliberately NOT a transport, listener, or service-handler test — those are
// tasks 5290+. If this links and runs, the pinned archives configured offline
// from committed vendor/ sources and produced working targets.

#include <string>

#include <catch2/catch_test_macros.hpp>
#include <grpcpp/grpcpp.h>

#include "smoke.grpc.pb.h"

namespace smoke = centurion::grpc_vendor_smoke::v1;

TEST_CASE("vendored Protobuf codegen round-trips a generated message",
          "[grpc][vendor][smoke]") {
  smoke::PingRequest request;
  request.set_token("ping");

  std::string wire;
  REQUIRE(request.SerializeToString(&wire));

  smoke::PingRequest parsed;
  REQUIRE(parsed.ParseFromString(wire));
  REQUIRE(parsed.token() == "ping");
}

TEST_CASE("grpc_cpp_plugin emits a usable service stub type",
          "[grpc][vendor][smoke]") {
  // The generated stub type existing at compile time proves grpc_cpp_plugin ran
  // and its output links against the gRPC C++ client surface.
  using Stub = smoke::VendorSmoke::Stub;
  STATIC_REQUIRE(sizeof(Stub) > 0);

  std::shared_ptr<grpc::Channel> channel = grpc::CreateChannel(
      "127.0.0.1:0", grpc::InsecureChannelCredentials());
  std::unique_ptr<smoke::VendorSmoke::Stub> stub =
      smoke::VendorSmoke::NewStub(channel);
  REQUIRE(stub != nullptr);
}

TEST_CASE("gRPC C++ runtime symbols link", "[grpc][vendor][smoke]") {
  const grpc::Status ok = grpc::Status::OK;
  REQUIRE(ok.ok());

  // Referencing a server symbol forces the server half of grpc++ to link.
  grpc::ServerBuilder builder;
  static_cast<void>(builder);

  REQUIRE_FALSE(std::string(grpc::Version()).empty());
}
