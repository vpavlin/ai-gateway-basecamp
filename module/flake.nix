{
  description = "AI Gateway Basecamp ui_qml module: a pure QML view over ai_gateway_core, and the provider of the ai.ask / ai.chat intents (Basecamp 0.3).";

  inputs = {
    logos-module-builder.url = "github:logos-co/logos-module-builder/c1572d8fab858151e2547c752a856dc96215c290";   # tag 0.4.0 (Basecamp 0.4.x), pinned to its commit
    ai_gateway_core.url = "path:../ai_gateway_core";
  };

  outputs = inputs@{ logos-module-builder, ... }:
    logos-module-builder.lib.mkLogosQmlModule {
      src = ./.;
      configFile = ./metadata.json;
      flakeInputs = inputs;
    };
}
