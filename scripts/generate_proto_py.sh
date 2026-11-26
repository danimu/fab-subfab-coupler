#!/usr/bin/env bash

# Generates the Python gRPC stubs from ../proto into .proto-gen/. Needs the project venv (grpcio-tools).
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"

python -c "import grpc_tools" 2>/dev/null || {
  echo "error: grpcio-tools not found, activate the project venv first (source .venv/bin/activate)" >&2
  exit 1
}

mkdir -p ../simulation/.proto-gen
python -m grpc_tools.protoc -I ../proto \
  --python_out=../simulation/.proto-gen \
  --grpc_python_out=../simulation/.proto-gen \
  ../proto/fab_eda.proto
