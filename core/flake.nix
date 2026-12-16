{
  description = "dufs_core: Basecamp core module that talks to dufs file servers";

  inputs = {
    # Basecamp 0.3.x: builder 0.3.1 (release tag).
    logos-module-builder.url = "github:logos-co/logos-module-builder/0.3.1";
    # Logos Storage (the host's node). Pinned: master once pulled in an API break. v3.2.0 (libstorage
    # 0.6.1: the new network, relays that carry data) keeps every call and event dufs_core uses from 3.0.1.
    storage_module.url = "github:logos-co/logos-storage-module/v3.2.0";
    # The same API, served by a Storage node elsewhere (its REST API): Settings → Storage node.
    storage_gateway.url = "github:vpavlin/logos-storage-gateway/585aba6d22916895856f6830822e04e981b5f51e?dir=module";
  };

  outputs = inputs@{ logos-module-builder, ... }:
    logos-module-builder.lib.mkLogosModule {
      src = ./.;
      configFile = ./metadata.json;
      flakeInputs = inputs;
    };
}
