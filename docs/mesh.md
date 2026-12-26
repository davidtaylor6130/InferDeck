# Mesh: several InferDeck machines

A mesh shares work between machines that each run InferDeck. The machine that
receives a request runs it, or passes the whole request to another machine that
finishes it clearly earlier. One request always runs on one machine. The design
and its reasons are in [ADR 0003](adr/0003-mesh.md).

## Set up

Make one secret and put the same `mesh` block into the configuration of every
machine:

```bash
openssl rand -hex 32
```

```yaml
mesh:
  name: desk                       # shown in logs and in the mesh status
  secret: "<64 hex characters>"    # the same on every machine
  listen: "0.0.0.0:11437"          # leave out: this machine only sends requests
  peers: ["192.0.2.20:11437"]      # leave out: this machine only receives requests
```

Open port 11437 between the machines, not to the internet. A machine ignores its
own address in `peers`. Without the block nothing changes: no port, no thread.

In Docker, publish the port with `ports: ["11437:11437"]` and list the address of
the host, not of the container.

## What is shared

| Request | Shared |
|---|---|
| Chat, Responses, embeddings, decisions | Yes |
| Speech, transcription | Yes |
| Images, image edits, music, video through the API | Yes |
| Anything made on the dashboard | No, it runs on the machine that you opened |

These requests stay on the machine that received them: requests without a model,
voice sessions and stored voices when the model is installed there, and requests
from the key that holds the background lease.

`GET /v1/models` also lists models that only another machine has.

## When a request moves

- An idle machine keeps its requests.
- Otherwise InferDeck compares the queue, the time to load the model, the measured
  speed and the prompt that a conversation has already cached. The other machine must
  be faster by 1 second or 20 percent, whichever is more.
- When both machines have the model, the runtime and files must be the same, and the
  other machine needs at least the same context size and functions. Give the model the same
  name on both.
- Both machines need the same major and minor InferDeck version.
- A machine does not take requests for a model that it moved to the NAS. After a restart
  it also cannot compare that model's files, so it brings the model back instead of
  using another machine.
- Memory rules stay on each machine. With several graphics cards, each card is
  counted separately.

The estimate uses average times. After a start the averages are unknown, so the first
choices can be slower than needed.

## When a machine fails

| Event | What the client sees |
|---|---|
| The other machine is off or refuses | The request runs elsewhere |
| It fails before the answer starts | The request runs once more, here if possible, else `503 mesh_peer_lost` |
| It fails during a stream | An error event with the code `mesh_peer_lost`; the stream ends |
| It stops answering without closing the connection | The same, after 30 seconds |
| No reachable machine has the model | `503 mesh_peer_unavailable` with `Retry-After` |

## Check it

`GET /api/inferdeck/v1/mesh` on the normal port lists every peer with its state
(`ready`, `draining`, `offline`, `incompatible` or `self`), its last error, its
graphics cards and its models. It is a control route. The dashboard has no mesh page yet.

A relayed request is recorded on the machine that ran it, with the name of the API
key. The other machine writes one `mesh_relayed` log line with the request ID.

## Security

The machines talk over TLS 1.2 with the shared secret as the key. A machine without
the secret cannot connect, and the port has no control routes. Every machine with the
secret can read the prompts that it receives. To remove a machine, change the
secret on all others.

## Not tested yet

Two processes on one Linux computer were tested. Two real machines, Windows, macOS
and graphics cards were not.
