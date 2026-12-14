{
  description = "AI Gateway CORE module: one OpenAI-compatible way in to local and private AI for Logos apps (Basecamp 0.3).";

  inputs = {
    logos-module-builder.url = "github:logos-co/logos-module-builder/c1572d8fab858151e2547c752a856dc96215c290";   # tag 0.4.0 (Basecamp 0.4.x), pinned to its commit
    # connector modules (ai-connector/1), optional: their contracts, for modules().<name>
    private_ai_core = {
      url = "path:/home/vpavlin/private-ai-proto/basecamp/private_ai_core";
      inputs.logos-module-builder.follows = "logos-module-builder";
    };
    routstr_core = {
      url = "path:/home/vpavlin/private-ai-proto/basecamp/routstr_core";
      inputs.logos-module-builder.follows = "logos-module-builder";
    };
  };

  # mkLogosModule: a headless core module; the plugin glue is generated from
  # src/ai_gateway_core_impl.h (universal authoring).
  outputs = inputs@{ logos-module-builder, ... }:
    logos-module-builder.lib.mkLogosModule {
      src = ./.;
      configFile = ./metadata.json;
      flakeInputs = inputs;
    };
}
