# Shared runtime library path resolver for Condenser wrappers.
_condenser_setup_env() {
  local root="$1"
  local pw_home=""
  pw_home="$(getent passwd "$(id -u)" 2>/dev/null | cut -d: -f6 || true)"
  local d
  for d in "$root/lib" "${WGPU_HOME:+${WGPU_HOME}/lib}" "${HOME:+${HOME}/.local/opt/wgpu-29/lib}" "${pw_home:+${pw_home}/.local/opt/wgpu-29/lib}" "${pw_home:+${pw_home}/.local/wgpu-native/lib}"; do
    if [ -n "$d" ] && [ -d "$d" ]; then
      export LD_LIBRARY_PATH="${d}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
    fi
  done
  export CONDENSER_IN_HOST=1
}
