export module centurion.daemon.model;

// The daemon's model-facing surface as one module. Each partition was
// previously a standalone `centurion.daemon.model_*` module; they are
// re-exported together because consumers (the engine composition root and the
// qualification/refresh tests) invariably need several at once, and because the
// partitions import each other freely — adapter profiles are expressed in terms
// of the compatibility contract, which is expressed in terms of the tool
// protocol and the reviewed manifest.
export import :adapter_profiles;
export import :catalog_subscription;
export import :compatibility_contract;
export import :qualification;
export import :refresh;
export import :reviewed_manifest;
export import :tool_protocol;
