# ------------------------------------------------------------------------------
# centurion::daemon_model — the daemon's model-facing surface as one C++ module,
# `centurion.daemon.model`. Each partition was previously a standalone
# `centurion.daemon.model_*` module; they were merged because the partitions
# import each other freely and consumers needed several at once.
#
# Unlike ../service, nothing here touches generated Protobuf headers, so the
# modules-first rule applies normally: interface units are partitions and the
# three .cpp files are module implementation units.
#
# This library sits above ../service and consumes `service::chat_prerequisite_gate`
# (model refresh publishes runtime evidence into it); the dependency runs in that
# direction only — nothing in service/ imports this module.
# ------------------------------------------------------------------------------
add_library(centurion_daemon_model STATIC)
add_library(centurion::daemon_model ALIAS centurion_daemon_model)

target_sources(
  centurion_daemon_model
  PRIVATE model_qualification.cpp model_refresh.cpp model_tool_protocol.cpp
  PUBLIC FILE_SET
         CXX_MODULES
         FILES
         model.cppm
         model_adapter_profiles.cppm
         model_catalog_subscription.cppm
         model_compatibility_contract.cppm
         model_qualification.cppm
         model_refresh.cppm
         model_tool_protocol.cppm
         reviewed_model_manifest.cppm)

set_target_properties(centurion_daemon_model PROPERTIES CXX_MODULE_STD ON)

target_link_libraries(
  centurion_daemon_model
  PUBLIC centurion::async centurion::daemon_service centurion::http centurion::model centurion::store
  PRIVATE centurion::identity centurion::log centurion::options centurion::warnings simdjson)
