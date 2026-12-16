# zenoh-pico gateway router: specification

Status: **draft 0.1**, for review before implementation.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are to be read as in RFC 2119.

## 1. Scope

This document specifies a minimal zenoh router built into zenoh-pico, for a microcontroller
that connects one or more CAN FD buses to a zenoh network over Ethernet:

```
                        Linux SBC
                     ┌────────────┐
                     │   zenohd   │
                     └─────┬──────┘
                           │ TCP (Ethernet)
                  ┌────────┴────────┐
                  │     gateway     │  microcontroller, zenoh-pico
                  │  (this router)  │  node 127 on every bus
                  └──┬──────────┬───┘
            CAN FD   │          │   CAN FD
       ┌─────┬───────┴┐       ┌─┴──────┬─────┐
     dev 1  dev 2   dev 3   dev 1    dev 2  dev 3
             bus 0                  bus 1
```

The gateway forwards zenoh **network messages** between its **faces**, following the
declarations it has received. It does not decode payloads, keep samples, or have key
expressions configured. It replaces the bridge design (two sessions that copy samples between
fixed key lists).

### 1.1 Goals

- Devices on any bus can publish, subscribe, query, answer queries and declare liveliness
  tokens, and reach anything upstream, on the same bus, or on another bus.
- Traffic crosses a link only when something on the far side has declared an interest in it.
- Forwarding cost is one route lookup and one re-encode of the message header, with the
  payload passed through untouched.
- Bounded memory: every table has a compile-time size, and running out of room is handled.
- No configuration of key expressions.

### 1.2 Non-goals

- Meshes of routers. The gateway has exactly one upstream face and is the only router on each
  of its buses. There is no link-state protocol, gossip or failover.
- Scouting. The upstream endpoint is configured.
- Access control, downsampling, or interceptors.
- Storages or caching.
- Routing between two gateways other than through zenohd.

## 2. Terms

| Term | Meaning |
|---|---|
| Gateway | The microcontroller running this router. |
| Face | One neighbour the gateway exchanges network messages with: a device on a bus, zenohd, or the gateway's own session. |
| Bus face | A face for one device, over a CAN unicast session. |
| Upstream face | The face for zenohd, over TCP. Exactly one. |
| Local face | The gateway's own application session (its own publishers, subscribers, queryables). |
| Entity | A subscriber, queryable or liveliness token declared on a face. |
| Route | The set of faces a message is sent to. |

## 3. Topology

### 3.1 Devices

- Every device is a zenoh-pico **client** with one unicast session, connected to the gateway on
  its bus: `can/<iface>:127#id=auto`.
- Devices get their node ID from the gateway's allocator (node IDs 1–63), so they need no
  per-device configuration. Devices MAY use a static ID (64–126), and then use 29-bit unicast
  identifiers instead of the compact 11-bit ones.
- Devices do not need to know about one another. There is no multicast traffic on the bus.

This is what the CAN link on this branch already provides: the bus router is node 127, clients
with a dynamic ID talk to it over compact 11-bit identifiers, and the bus router sends beacons
and can run the allocator (`can/<iface>#id=127;allocator=true`).

### 3.2 Gateway

- Listens on each bus as node 127 with the allocator enabled: one listen endpoint per bus.
- Connects to zenohd as a **client**: zenohd routes for clients, and the gateway needs nothing
  that a router-to-router link adds.
- Advertises `whatami = router` in its `InitAck` on bus faces, so devices treat it as their
  router.
- MUST be the only bus router on each of its buses. A gateway that hears another node's beacon
  on a bus MUST NOT open its listener there and MUST report the conflict.

### 3.3 Loop freedom

The faces form a tree rooted at zenohd, with the gateway as the only branching point below it:

- The gateway MUST NOT send a message back to the face it came from.
- Devices are clients and never forward.
- zenohd never sends a client's message back to that client.

So no message can reach the same face twice, and no duplicate suppression is needed.

## 4. State

### 4.1 Per face

| State | Contents |
|---|---|
| Remote key-expression IDs | The IDs the neighbour declared with `D_KEYEXPR`, mapped to full key expressions. |
| Local key-expression IDs | The IDs the gateway declared to the neighbour, mapped to full key expressions. |
| Entities | Each subscriber, queryable and token the neighbour declared: its entity ID and key expression. Queryables also keep their `complete` flag. |
| Interests | The neighbour's open `Interest`s that have the future flag: their ID, key expression and entity kinds. |
| Pending requests | See §6.3. |
| Pending interests | See §6.5. |

### 4.2 Routing table

One table for the whole gateway, keyed by key expression. Each entry holds the key
expression and, for each kind of entity (subscriber, queryable, token), the set of faces that
declared one matching **exactly** that key expression, with a count per face.

- The table is the union of all faces' entities. When the count for a face reaches zero the face
  is removed from the entry, and the entry is removed when no face remains.
- Route lookups intersect the message's key expression with every entry. Implementations
  MAY cache the result per (source face, key expression) and MUST drop the cache whenever
  the table changes. zenoh-pico's queryable LRU cache is a model for this.
- As built, `Z_ROUTER_ROUTE_CACHE` routes are cached per (kind, key expression), with whether
  zenohd's entities on the key are known; the source face is removed after the lookup. Every
  change to the entity or interest tables makes cached routes stale. Least recently used routes
  make room.

### 4.3 Sizes

All of these are compile-time constants with `#ifndef` defaults:

| Constant | Meaning | Default |
|---|---|---|
| `Z_ROUTER_MAX_DOWN` | Listen transports (buses) | 4 |
| `Z_ROUTER_MAX_FACES` | Faces of all kinds, local and upstream included; at most 64 | 32 |
| `Z_ROUTER_MAX_ENTITIES` | Subscribers, queryables and tokens of all faces, zenohd's included | 96 |
| `Z_ROUTER_MAX_KEYS` | Distinct (kind, key expression) pairs | 64 |
| `Z_ROUTER_MAX_PENDING_REQUESTS` | Forwarded queries in flight | 16 |
| `Z_ROUTER_MAX_INTERESTS` | Interests of all faces: future ones, and current ones waiting for zenohd | 32 |
| `Z_ROUTER_MAX_WIRE_KEYS` | Keys the gateway may declare an ID for to devices; 0 sends whole keys | 32 |
| `Z_ROUTER_ROUTE_CACHE` | Cached routes; 0 disables the cache | 16 |
| `Z_ROUTER_REQUEST_TIMEOUT_MS` | Longest a forwarded query waits for its finals, and the wait for one with no timeout | 10000 |

When a table is full:

- A declaration that does not fit MUST be dropped and logged. The neighbour is not told: zenoh
  has no negative acknowledgement for declarations. The gateway SHOULD count these drops and
  expose the count (§9).
- A query that does not fit MUST be answered at once with a `ResponseFinal`.

## 5. Declarations

### 5.1 From a bus face or the local face

When a face declares an entity:

1. Record it in the face's entities and add the face to the routing table entry.
2. If this is the first face with an entity of this kind on this key expression, declare a
   matching entity on the upstream face, with an entity ID the gateway allocates.
3. Send the declaration to every other face with an open future `Interest` that matches it
   (§6.5), each with an entity ID the gateway allocates for that face.

When a face undeclares an entity, or the face closes, do the reverse: remove it, and undeclare
upstream when the last face with an entity of that kind on that key expression is gone.

This aggregation means zenohd sees at most one subscriber per key expression from the gateway,
however many devices declared it.

### 5.2 From the upstream face

zenohd sends the gateway declarations only in reply to `Interest`s the gateway sent (§6.5).
The gateway records them like any other face's, and sends them on to the bus faces whose
interests asked for them.

The gateway MUST NOT send an `Interest` for `**` upstream on its own behalf. On a large
network the reply would be far larger than the gateway's memory. It asks only for what its
faces ask for.

### 5.3 Key expressions

- Wire expressions in incoming messages are resolved against the source face's remote IDs.
- On outgoing faces, the gateway SHOULD declare a key-expression ID with `D_KEYEXPR` for each
  key expression it forwards repeatedly, and use it with an empty suffix. On CAN this matters:
  a full key expression in every `Push` costs bytes in every frame.
- Key-expression IDs are local to each face. The gateway MUST NOT pass a neighbour's ID to
  another face.

As built, the gateway declares IDs to device faces only: the upstream link is Ethernet, and the
session's own IDs are already declared there. A table of `Z_ROUTER_MAX_WIRE_KEYS` keys remembers
the keys forwarded to devices; from a key's second forward, each device it goes to is declared an
ID for it before its first use, and publications, queries and replies to that device carry the ID.
The ID is declared and used while the device's transport peer mutex is held, so no other sender
can use it on that device first. When the table is full, the least recently used key makes room,
and the devices that had its ID are sent `U_KEYEXPR` once the mutex is released; any message using
the ID was sent before. IDs are not reused while in use, so a late message never resolves to
another key. A device that takes a freed face is declared IDs anew.

## 6. Forwarding

The forwarding step takes one received network message and its source face. It runs in the
receive task of the source transport (§8).

### 6.1 Push (put, delete)

1. Resolve the wire expression.
2. The route is every face, other than the source, that has a subscriber whose key expression
   intersects it. The local face's subscribers are delivered through the normal session path.
3. For the upstream face: if the gateway knows zenohd's subscribers for this key expression
   (from an `Interest` it sent), send only when one matches. Otherwise send. Sending when in
   doubt only costs Ethernet bandwidth, which is cheap.
4. Re-encode the wire expression for each destination face (§5.3), and send. Priority,
   congestion control, express, reliability, timestamp, encoding, attachment and payload
   MUST be passed through unchanged.

### 6.2 Request (queries)

1. The route is every face, other than the source, that has a queryable whose key expression
   intersects the query's, filtered by the query's target:
   - `BEST_MATCHING`: the faces with a complete queryable if any, otherwise all of them.
   - `ALL` and `ALL_COMPLETE`: all of them, or only the faces with complete queryables.
   The upstream face is included unless the gateway knows zenohd has no matching queryable.
2. If the route is empty, answer at once with a `ResponseFinal`.
3. Otherwise, create a pending request: the source face, the source's request ID, the set of
   destination faces still to answer, and a deadline (the query's timeout, capped at
   `Z_ROUTER_REQUEST_TIMEOUT_MS`).
4. Send the request to each destination face with a request ID the gateway allocates for that
   face.

### 6.3 Response and ResponseFinal

- A `Response` from a destination face is matched to its pending request by (face, request ID),
  its request ID is replaced by the source's, and it is sent to the source face.
- A `ResponseFinal` removes its face from the pending request. When no face remains, the
  gateway sends one `ResponseFinal` to the source and frees the entry.
- When the deadline passes, the gateway sends the `ResponseFinal` and frees the entry. Later
  responses for it are dropped.
- When a destination face closes, it is removed from every pending request it is part of.
  When the source face closes, its pending requests are freed without a reply.

The gateway does no consolidation. The querier's session does it, as it would with a direct
connection.

The gateway uses one request ID of its own for all of a query's destinations: each destination
face still sees IDs from a single sender. zenoh-pico does not send a query's target, so queries
from zenoh-pico devices arrive as `BEST_MATCHING`. For `BEST_MATCHING`, a complete queryable
matches only a query whose key it includes.

The gateway's session takes part as the local face. Its queries get one `ResponseFinal` from the
gateway, whatever the route, so it expects exactly one final in router mode. A query sent to it
gets the gateway's request ID, and its replies come back through the gateway like any face's.

Allocating request IDs per destination face removes the problem of colliding request IDs that
the multicast design has: every face sees IDs from a single sender.

### 6.4 Liveliness

Liveliness tokens are entities (§5) and are routed like subscribers. A liveliness query is a
`Request` routed to faces with matching tokens. When a face closes, its tokens are undeclared
on the faces they were declared to, so other faces see the device go away.

### 6.5 Interest

zenoh-pico sends an `Interest` when an application declares a publisher or a querier, to learn
which subscribers or queryables match it (write-side filtering, `src/net/filtering.c`). A
publisher whose interest finds nothing does not send, so answering interests accurately is
what keeps unwanted traffic off the bus. `z_put` and `z_get` without a declared publisher or
querier are not filtered.

When a face sends an `Interest`:

1. **Current**: reply with a declaration for every matching entity on every other face,
   tagged with the interest ID. If the upstream face is not the source, also forward the
   interest upstream with an interest ID the gateway allocates, and record a pending
   interest. Send the `DeclareFinal` to the source once the local reply is sent and zenohd's
   `DeclareFinal` has arrived, or after `Z_ROUTER_REQUEST_TIMEOUT_MS`.
2. **Future**: record the interest on the face. Later matching declarations from other faces
   are sent to it (§5.1). If forwarded upstream, the upstream interest stays open until the
   source closes it with an `Interest` final, or the source face closes.
3. When several faces have future interests upstream that overlap, the gateway MAY merge
   them into one upstream interest with the wider key expression.

The gateway's own interests upstream exist only while a face below needs them.

As built:

- An interest is answered from the entity table. For an aggregate interest, the answer is one
  entity of each kind asked for on the interest's own key (on `**` when unrestricted), under the
  interest's ID, while any entity matches: zenoh-pico's aggregate interests accept only a
  declaration on exactly their key. Otherwise, each matching entity is declared under an entity
  ID the gateway gives it on all faces. The local face is answered through the session's own
  declaration handling.
- Interests are forwarded upstream one for one, without merging. An interest received while the
  upstream is down is answered at once, and forwarded when it comes back.
- What zenohd declares in answer to a forwarded future interest is kept as the upstream face's
  entities while a forwarded future interest covers it, and declared to faces like any face's
  entities. Answers to a current-only interest, such as a liveliness query, go straight to its
  face and are not kept.
- Once zenohd has answered a forwarded future interest (its `DeclareFinal` came), the gateway
  knows zenohd's subscribers or queryables on the keys the interest includes. Publications and
  queries on those keys go upstream only when one matches (§6.1, §6.2); on any other key they
  always go.
- When the upstream reconnects, the upstream face's entities are dropped (and undeclared to the
  faces that heard of them), current interests waiting for zenohd get their `DeclareFinal`, and
  every future interest is forwarded again, current too.
- Interests zenohd sends are the session's, as they are for a client.

### 6.6 OAM

`OAM` messages are not forwarded.

## 7. Quality of service

- **Priority**: preserved end to end. On CAN it sets the identifier's priority field, as for any
  batch.
- **Congestion control**: a destination face whose transmit path is full MUST NOT stall the
  source's receive task for long:
  - `DROP` messages are dropped for that face.
  - `BLOCK` messages wait for room up to `Z_CAN_TX_TIMEOUT_MS` on CAN faces, then are dropped
    for that face and counted.
  - As built, the message's congestion control is passed to the destination transport, which
    does this; each failed send is counted (§9).
  - Other destinations are not affected.
- **Reliability**: passed through. CAN faces are best effort, as on any unreliable link. A
  reliable message from upstream can be lost on a bus.
- **Express**: passed through. The destination transport sends express messages without
  batching.

## 8. Concurrency

- All of a session's tasks run on one executor thread, as in zenoh-pico today. One router
  read task waits on the sockets of every transport at once and processes whichever is
  ready, so a quiet transport never delays another. Forwarding runs in that task.
- Sending to a face takes that transport's peer and transmit mutexes. Only the read task
  holds one transport's locks (the source's) while taking another's; application threads
  lock one transport at a time, so the locks cannot deadlock.
- One mutex protects the routing table, the face tables and the pending tables. Route
  lookup happens under it; sending happens after it is released, from a short list of
  destinations and pre-encoded wire expressions.
- The local face's callbacks run in the receive task, as today. A callback that blocks stalls
  forwarding from that transport, so application code on the gateway should stay short.

## 9. Observability

The gateway SHOULD expose, through its admin space or a logging hook:

- the faces, with their transport, node ID, ZID and lease state;
- the routing table;
- counters: messages forwarded per face and direction, messages dropped by congestion,
  declarations dropped for lack of room, queries timed out.

As built, with `Z_FEATURE_ADMIN_SPACE`, `@/<zid>/pico/router` answers with a JSON object: the
devices, entities, interests, pending queries and key-expression IDs in use, and counters of
publications forwarded, publications kept from the upstream, queries forwarded, queries answered
at once, failed sends, entities and interests dropped for lack of room, and key-expression IDs
declared. The counters are totals for the gateway, not per face, and wrap at 2^32. The faces and
the routing table themselves are not exposed yet.

## 10. Configuration

```
mode    = router
listen  = can/can0#id=127;allocator=true
listen  = can/can1#id=127;allocator=true
connect = tcp/192.168.2.1:7447
```

- `mode=router` requires `Z_FEATURE_ROUTER=1`.
- Every `listen` endpoint becomes one transport, up to `Z_ROUTER_MAX_DOWN`. In builds with
  `Z_FEATURE_ROUTER`, `listen` takes several values, as `connect` does.
- The `connect` endpoints are the upstream's, tried in order as a client's are: the first that
  opens is the upstream.
- The upstream connection follows zenoh-pico's client retry and lease behaviour. While it is
  down, routing between buses and the local face continues, and the gateway redeclares its
  aggregated entities upstream when it reconnects.

## 11. Implementation in zenoh-pico

### 11.1 Feature flag

`Z_FEATURE_ROUTER`, off by default. It needs `Z_FEATURE_MULTI_THREAD`, `Z_FEATURE_UNICAST_PEER`,
`Z_FEATURE_INTEREST`, `Z_FEATURE_PUBLICATION`, `Z_FEATURE_SUBSCRIPTION`, `Z_FEATURE_QUERY` and
`Z_FEATURE_QUERYABLE`: the network-message encoder only has the cases for the features that
are on, and the router re-encodes every kind of message. Code for routing goes under
`src/session/router/`, which the CMake and Zephyr builds already pick up.

### 11.2 Several transports per session

A session holds exactly one transport (`_z_session_t._tp`), used in about 90 places. In peer
mode, the extra peers of that transport share its link, buffers and sequence numbers, so a
CAN bus and a TCP connection cannot share one transport. In router mode:

- `_tp` is the upstream: an ordinary client transport, opened by the existing client path.
  `z_info`, the admin space, reconnection and the replay of the session's declarations keep
  working unchanged.
- Each `listen` endpoint is opened as a listening unicast transport in an array in the
  session's router state. Each device is one peer of it, and so one bus face.
- The read and lease tasks today decide between client and peer behaviour from the
  session's mode. Each transport gets its own mode instead: client for the upstream, peer
  behaviour (advertising `whatami = router`) for each bus.

### 11.3 Hooks

The local face goes through the same paths as any other face:

- Every transport hands received network messages, with their peer, to one function:
  `_z_handle_network_message` (`src/session/rx.c`). In router mode it calls the router first,
  which forwards to other faces and passes the message on to the existing local handling only
  when the local face is in the route.
- The session's own outgoing messages all go through `_z_send_n_msg`. In router mode it hands
  them to the router as messages from the local face.
- Sending to one face uses a helper that sends to one peer of any transport, factored out of
  `_z_send_n_msg`.

### 11.4 Reuse

- Network-message codec and the per-peer key-expression tables (`_z_transport_peer_common_t`,
  resolved with `_z_get_keyexpr_from_wireexpr`).
- Key-expression intersection and inclusion (`src/session/keyexpr.c`).
- Interest handling (`src/session/interest.c`) for replies to current interests.
- The CAN link's bus router role, allocator and beacon (`src/link/transport/can/can_link.c`).

### 11.5 Testing

- On Linux, with vcan: two `vcan` buses, a gateway process, devices as separate processes,
  and zenohd. Cases: publication from a device to upstream; from upstream to a device;
  between devices on the same bus and on different buses; queries in each direction;
  liveliness tokens appearing and disappearing when a device leaves; no traffic on a bus for
  keys nobody there subscribes to.
- Unit tests for the routing table and pending tables, with no transports.
- On Zephyr (phase 6): one board with two CAN FD controllers and Ethernet.

## 12. Phases

0. Prerequisites: the feature flag, a mode per transport, `whatami = router` in handshakes,
   sending to one peer of any transport, and two fixes (Del attachments are lost in the
   codec; remote declarations from different peers collide).
1. Several transports per session; Push forwarding with declarations, upstream and any number
   of buses; subscriber interests answered as in §6.5; subscribers redeclared upstream on
   reconnection. Done.
2. Queries, with request ID remapping and final aggregation; queryables aggregated upstream,
   which is complete while any of the queryables it stands for is. Done.
3. Interest forwarding and write-side filtering, upstream filtering by zenohd's declarations,
   liveliness, and interests forwarded again on reconnection. Done.
4. Key-expression ID declaration on device faces; route caching; counters in the admin space.
   Done.
5. Optional: a multicast face per bus, for high-rate traffic between devices on one bus
   without crossing it twice.
6. Zephyr: the build option, waiting on CAN sockets that have no file descriptor, a gateway
   example, and table sizes for the target's RAM. Until then the router is Linux only.

## 13. Open questions

1. **Upstream as client or peer.** As a client, zenohd routes for the gateway but may handle
   a client that declares many entities on behalf of others less efficiently. As a peer, the
   gateway would have to take part in peer-to-peer behaviour it does not otherwise need.
   Client is assumed here; check zenohd's behaviour with a client that aggregates.
2. **Bus devices that are peers.** Do any devices need peer mode, for example to run without
   the gateway? If so, the multicast face (phase 5) moves earlier.
3. **Unreliable CAN faces.** Should the gateway retry or tell the source about messages lost
   on a bus, or is best effort enough for every use?
4. **Lease and allocation.** When a device's lease expires, the gateway removes its face and
   its node ID becomes free after `_Z_CAN_ID_HOLD_MS`. Check that a device that restarts and
   gets the same node ID is seen as a new face, and its old entities are removed first.
5. **Upstreaming.** Whether this belongs in zenoh-pico upstream, and in what form. ZettaScale
   should be asked before phase 1, since §11.2 touches core session code.
