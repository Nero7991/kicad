#!/bin/sh
# Regenerate journal_commands_pb2.py and schematic_wiring_commands_pb2.py from api/proto.
# Needs protoc, or: pip install grpcio-tools.  Run from anywhere.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

protos="common/commands/journal_commands.proto schematic/schematic_wiring_commands.proto"

if command -v protoc >/dev/null 2>&1; then
    protoc -I "$root/api/proto" --python_out="$tmp" $protos
else
    python3 -m grpc_tools.protoc -I "$root/api/proto" --python_out="$tmp" $protos
fi

# Use kipy's copy of the shared types, so each .proto file is registered once.
for out in common/commands/journal_commands_pb2.py schematic/schematic_wiring_commands_pb2.py; do
    sed 's/^from common\.types import /from kipy.proto.common.types import /' \
        "$tmp/$out" > "$here/$(basename "$out")"
    echo "wrote $here/$(basename "$out")"
done
