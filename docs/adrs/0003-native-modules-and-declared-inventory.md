# Native modules, persistent recovery and declared peripherals

## Decision

The resident firmware's ownership of the RGB LED while the board is idle or deploying changed in [ADR 0004](0004-native-controls-and-status-led.md).

One authenticated ESP32-S3 controls the demo peripherals. The Relay stores an operator's assembly selection. The board maps instance IDs to fixed GPIOs, acknowledges applied revisions and supplies the inventory shown to agents. An operator declaration and an observation from physical I/O carry different evidence. The board's resources expose both the identity source and the application capabilities registered by the current ELF.

Trusted applications own their peripherals. Host ABI v2 provides module registration, message exchange and lifecycle hooks. The compiler kit carries matching native headers and an import catalog. Applications use native functions, registers and their own compatible driver sources. The boot button, LED, screen and USB class logic belong to modules. A running application must release resources on stop or the resident firmware recovers through a controlled restart.

This supersedes the cold-boot behavior in ADR 0001. Two physical Flash slots retain the current and previous healthy images. Candidate qualification runs in PSRAM. An ordinary restart restores the current healthy image locally. A manual stop survives reboot. An attributed application fault leaves the base firmware waiting for an explicit recovery decision. A power cut while overwriting the oldest slot can temporarily leave one verified image. Slot data and metadata are validated before activation.

The bare HTTPS origin and canonical MCP path serve the same authenticated protocol. Tools and resources share the same data. Attachment credentials are issued on request. The optional operator page holds a separate credential and never changes actual wiring.
