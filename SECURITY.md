# Security policy

## What this repository is

Int-BitGPT is research code. It is an integer inference oracle, a proof
harness for it, and an FPGA port of the same arithmetic. It is not a service,
it has no users to authenticate, no network listener, no privileged component,
and no security boundary it is trying to hold. Nothing here should be treated
as hardened, and none of it belongs in a system where a wrong answer or a
crash matters.

No keys, tokens or credentials are required or intentionally distributed
with this repository. If you believe you have found one, that is a bug worth
reporting, and the report should say which file and which line rather than
quoting the value.

## The one place bytes leave the host

`ports/fpga/tools/protocol_host.py`, `ports/fpga/tools/model_end_host.py` and
`ports/fpga/tools/icepi_uart_check.py` open a local serial device — a
development FPGA board attached over USB — and speak the framed protocol in
`ports/fpga/PROTOCOL.md` to it. They take the device path from `--port`, write
only to that device, and reach no network. The device on the other end is
assumed to be the board you just programmed; the protocol authenticates
nothing and is not meant to.

Running these tools gives whatever is on that serial line the ability to feed
the host arbitrary frames. The host parses them defensively and fails closed,
but do not point it at a device you do not control.

## Reporting

Open a GitHub issue. Include the command you ran, the full output, and the
commit you ran it at. A reproduction beats a description.

If you have found something you would rather not open in public — a real
vulnerability in the host tools, or a secret committed by accident — say so in
an issue without the details and the maintainer will arrange a private
channel.

## What is in scope

- A tool that can be made to write outside the paths it was given.
- A parser in the host tools that can be driven to a crash or an infinite loop
  by frames from the wire.
- A committed secret.
- A gate or check that reports `PASS` on evidence it should have refused. That
  is the failure this project cares about most, even though it is a soundness
  bug rather than a security one; `make f2-tamper`, `make f2-tamper-ecp5` and
  `make f6-tamper` exist to catch exactly that class.

## What is not

- The model getting an answer wrong. That is a correctness question; open an
  ordinary issue with the failing input.
- Anything about the FPGA bitstream's resistance to physical attack. No such
  property is claimed.
