#!/bin/sh
# Regenerate journal_commands_pb2.py from api/proto/common/commands/journal_commands.proto.
# Needs protoc, or: pip install grpcio-tools.  Run from anywhere.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

if command -v protoc >/dev/null 2>&1; then
    protoc -I "$root/api/proto" --python_out="$tmp" common/commands/journal_commands.proto
else
    python3 -m grpc_tools.protoc -I "$root/api/proto" --python_out="$tmp" common/commands/journal_commands.proto
fi

# Use kipy's copy of the shared types, so each .proto file is registered once.
sed 's/^from common\.types import /from kipy.proto.common.types import /' \
    "$tmp/common/commands/journal_commands_pb2.py" > "$here/journal_commands_pb2.py"
echo "wrote $here/journal_commands_pb2.py"
