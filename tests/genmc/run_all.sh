#!/usr/bin/env bash
# Run every GenMC protocol model.  Requires the GenMC driver:
#   GENMC=/path/to/genmc bash tests/genmc/run_all.sh
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/.." && pwd)"
genmc="${GENMC:-genmc}"

if ! command -v "$genmc" >/dev/null 2>&1; then
  echo "genmc not found; set GENMC=/path/to/genmc" >&2
  exit 127
fi

shopt -s nullglob
models=("$@")
if [ ${#models[@]} -eq 0 ]; then
  models=("$root"/reclamation/genmc/*.cpp "$root"/threadpool/genmc/*.cpp \
          "$root"/broadcast_spmc/genmc/*.cpp)
fi

fail=0
for model in "${models[@]}"; do
  printf '\n== %s ==\n' "${model#"$root"/}"
  case "$model" in
    */broadcast_spmc/genmc/*)
      # BroadcastSPMC models use C++17 (inline variables / if constexpr) and
      # rely on --unroll to bound the producer/consumer retry loops under RC11.
      if ! "$genmc" --rc11 --unroll=8 -- -std=c++17 "$model"; then
        fail=1
      fi
      ;;
    *)
      if ! "$genmc" -- "$model"; then
        fail=1
      fi
      ;;
  esac
done

exit "$fail"
