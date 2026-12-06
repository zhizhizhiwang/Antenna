# Antenna v1 device protocol

The board connects to `/v1/device/ws` over TLS using its own bearer token. All control messages are JSON text with `v: 1` and a string `type`. UUIDs in JSON use canonical text. Authentication determines the device identity. A replacement connection supersedes the old session.

| Exchange | Fields and completion |
| --- | --- |
| hello → welcome | The board sends device_id, boot_id, target, board_profile, build_profile, host_abi, inventory_revision, identity_source, peripherals, active_deployment and limits. Each peripheral lists its instance, model, skill and connected GPIO signals. A validated hello replaces the last snapshot. |
| blob.begin → blob.accept → binary blocks → blob.ready | The sender declares transfer_id, purpose (elf, input or output), object_id, job_id, deployment_id, size_bytes, sha256 and media_type. The receiver checks capacity and continuous offsets, then verifies the complete object. An empty object needs no blocks. A failure returns blob.error. |
| deploy.begin → deploy.result | After ELF receipt, the Relay sends job_id, deployment_id, expected_active, inventory_revision, artifact_id, target, build_profile, host_abi and sha256. A successful response includes ok, deployment_id, operations and channels. A failure includes an error and the actual active_deployment if known. |
| app.invoke → app.result | The request includes job_id, deployment_id, request_id, operation, arguments and input_ids. Each input is ready before invocation. The response includes ok, value and output_ids, or an error. Outputs finish transfer before the response references them. |
| app.event → event.ack | event_id, deployment_id, name, uptime_ms, payload and output_ids identify one occurrence. The Relay acknowledges after persisting the event and dispatch record. Duplicates receive the same acknowledgement. |
| channel.open → channel.opened | channel_id, deployment_id and channel_name identify the channel. The board replies with ok or an error before the client receives a short-lived connection ticket. Either side can end the stream with channel.close. |

## Binary messages

A 21-byte prefix contains a one-byte kind, the 16 raw UUID bytes in network order, and a four-byte unsigned big-endian offset or sequence number. Object blocks use kind 1 and continuous byte offsets. Channel frames use kind 2 and independent sequence numbers per direction, starting at zero. A client connected to a dedicated channel WSS exchanges raw application payloads. The Relay adds and removes the device-link header. Incomplete objects are discarded on disconnect. Reliable controls have priority over lossy telemetry.

A module declares each channel's direction and maximum payload size. With `overflow: "drop_oldest"`, a new telemetry sample may replace a queued sample. Otherwise the board reports backpressure to the module with `-EAGAIN`. A module can retry on its next tick. The Relay terminates a non-lossy stream if its client cannot drain the bounded queue. Object transfers and control operations have independent completion acknowledgements.

## Deployment and recovery

A job identifies one deployment or invocation. Reusing a request ID with identical parameters returns the original job. Reusing it with different parameters conflicts. A deploy succeeds after module initialization and capability registration. A connection loss after dispatch can leave an outcome unknown. A hello containing the active deployment can confirm an installation. An uncertain side-effecting invocation is never replayed automatically.

