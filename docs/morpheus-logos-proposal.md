# Morpheus × Logos: a private, peer-to-peer transport for decentralised inference

*A proposal from the Logos side. First version November 2026, updated 2 December 2026 with a working prototype.*

## In one paragraph

Morpheus already has what a decentralised inference market needs: on-chain providers and bids, staked sessions,
signed messages and encrypted answers. What it lacks is a **network layer that matches**: a consumer connects straight
to each provider's public `host:port` over plain TCP. **Logos Delivery** is a peer-to-peer messaging network. We built a
prototype that carries Morpheus traffic over it, **with the Morpheus proxy-router unmodified**, and it works. This page
says what it does, what we measured, and what we'd like to do next with the Morpheus team.

## What works today

- **The whole Morpheus connection runs over Logos Delivery**: ping, capabilities, session request, prompts and streamed
  answers. A small bridge on each side carries the TCP bytes as sealed messages, so relays can't read them, whether or
  not the provider supports prompt encryption.
- **Consumer and provider don't connect to each other directly.** The provider needs no open port.
- **It runs inside Logos Basecamp**, the Logos desktop app platform. The "Morpheus over Logos" app starts the official
  proxy-router v7.20.0 as the consumer node, with a wallet created on the user's machine. Any OpenAI-compatible client
  on that machine can use it.
- **Providers are found by address.** A provider signs its bridge's key once with its on-chain key and announces it on
  Delivery. Consumers check the signature, so nobody else can announce a key for that provider.

**Tested on 1 December 2026:** a session opened and an answer streamed from a Basecamp on one machine to a provider on
another, over the public logos.test Delivery network.

**What that test was not:**

- The chain was a **local test chain running Morpheus's contracts** with locally minted MOR, not Base or Base Sepolia.
- Delivery ran with its rate limiting (RLN) **switched off**.
- It was one provider with a small model, one real user, and our own machines.

## What we measured

On the public logos.test network, with a fake model streaming up to 40 tokens/s per answer:

| Streams at once | Provider messages per 10 min | On the wire |
|---|---|---|
| 1 | 566 | 57 KiB/s |
| 2 | 1,028 | 103 KiB/s |
| 4 | 1,564, with many retransmits | 164 KiB/s |
| 8 | chats timed out | |

- **About 890 bytes of Morpheus data per streamed token.** Each token is signed and encrypted on its own. Our framing
  then adds 1.9× on top, which is ours to fix.
- **One fast stream at a time works well today; several don't yet.** We know about a batching bug and missing congestion
  control in our bridge. We haven't isolated whether the network itself also limits us.
- These are single runs with both bridges on one machine. Method and raw numbers:
  [rln-measurements.md](https://github.com/vpavlin/morpheus-logos/blob/main/docs/rln-measurements.md).

## Why this fits Morpheus

| Today | Over Logos Delivery |
|---|---|
| Every provider a consumer checks sees its IP address | The consumer never connects to the provider |
| A provider needs a publicly reachable `host:port` | No open port; home GPUs and machines behind NAT can serve |
| Prompt encryption depends on the provider's capabilities | Everything is sealed to the provider's bridge |
| A provider's address is public in the registry | It can stay private |

One more thing we noticed: at start, the provider node sends its registered endpoint to portchecker.io to test whether
the port is open, so a third party learns it. With this transport that check isn't needed.

**What it doesn't hide:** the session on chain still links a wallet to a provider, and the Delivery peers a node
connects to see its IP address. Hiding the sender from the network is what **Logos Mix** is for. We haven't tested it
with Morpheus.

## Asks

1. **Test MOR on Base Sepolia**, to move from our local chain to the real testnet. From the live contract values
   (provider stake 0.2 MOR, model stake 0.1 MOR, no minimum bid price), 50-100 MOR would cover a demo with testers.
2. **An endpoint convention for peer-to-peer providers** in the registry, for example `logos://…`. Today the registered
   endpoint has to be the consumer's local bridge address.
3. **Batching streamed tokens before signing and encrypting them**, for example every 250 ms. It would cut the bytes per
   answer substantially on any transport.
4. **A conversation** about what you'd want from this, and what would have to be true for you to adopt it.

## Next steps on our side

1. Fix the bridge: batch packing, binary framing, compression and congestion control, then measure again.
2. Move to Base Sepolia with a provider on real hardware, once test MOR arrives.
3. Open it to outside testers through the public Basecamp catalog.
4. Later: Logos Mix for sender anonymity, and payments that don't link a user to a provider.

## Links

- Code, design and decisions: <https://github.com/vpavlin/morpheus-logos>
- Measurements: <https://github.com/vpavlin/morpheus-logos/blob/main/docs/rln-measurements.md>
- Background research: <https://github.com/vpavlin/ai-gateway-basecamp/blob/main/docs/research-morpheus-p2p.md>

## Contact

Václav Pavlín, Logos.
