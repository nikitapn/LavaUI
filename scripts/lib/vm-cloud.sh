#!/usr/bin/env bash
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=lava.sh
source "$here/lava.sh"

distro=$1
shift
case "$distro" in
  arch)
    guest_label="Arch Linux"
    vm_dir=${VM_ARCH_DIR:-$LAVA_ROOT/.vm/arch}
    port_override=${VM_ARCH_PORT:-}
    default_ssh_port=2269
    image_url=https://geo.mirror.pkgbuild.com/images/latest/Arch-Linux-x86_64-cloudimg.qcow2
    sudo_group=wheel
    ssh_service=sshd
    ;;
  debian)
    guest_label="Debian 13"
    vm_dir=${VM_DEBIAN_DIR:-$LAVA_ROOT/.vm/debian}
    port_override=${VM_DEBIAN_PORT:-}
    default_ssh_port=2271
    image_url=https://cloud.debian.org/images/cloud/trixie/latest/debian-13-generic-amd64.qcow2
    sudo_group=sudo
    ssh_service=ssh
    ;;
  *) lava_die "unknown VM distribution: $distro" ;;
esac
launcher="scripts/vm-$distro"
vm_name="lava-$distro"
ssh_port="${port_override:-$default_ssh_port}"
vm_dir="$(realpath -m "$vm_dir")"
base="$vm_dir/$distro-cloud-base.qcow2"
disk="$vm_dir/$distro-clean.qcow2"
seed="$vm_dir/seed.iso"
key="$vm_dir/ssh-key"
uefi_vars="$vm_dir/uefi-vars.fd"

find_firmware() {
  for ovmf_code in /usr/share/edk2/x64/OVMF_CODE.4m.fd /usr/share/OVMF/OVMF_CODE_4M.fd; do
    ovmf_vars="${ovmf_code/CODE/VARS}"
    if [[ -r $ovmf_code && -r $ovmf_vars ]]; then
      return
    fi
  done
  lava_die "missing OVMF firmware (install edk2-ovmf on Arch or ovmf on Debian)"
}

init_vm() (
  local tool new_disk=0
  for tool in curl flock qemu-img ssh-keygen xorriso; do
    command -v "$tool" >/dev/null || lava_die "missing host tool: $tool"
  done
  find_firmware
  mkdir -p "$vm_dir"
  exec 9>"$vm_dir/init.lock"
  flock 9
  if [[ ! -f $disk ]]; then
    if [[ ! -f $base ]]; then
      lava_info "downloading the $guest_label cloud image"
      curl --fail --location --retry 2 --output "$base.partial" "$image_url"
      mv "$base.partial" "$base"
    fi
    qemu-img create -f qcow2 -F qcow2 -b "$base" "$disk" 48G
    rm -f "$vm_dir/known_hosts"
    new_disk=1
  fi
  if [[ ! -f $uefi_vars ]]; then
    cp "$ovmf_vars" "$uefi_vars"
  fi
  if [[ ! -f $key ]]; then
    ssh-keygen -q -t ed25519 -N '' -C "${vm_name}-vm" -f "$key"
  fi
  if [[ ! -f $seed || $new_disk -eq 1 ]]; then
    local seed_dir
    seed_dir="$(mktemp -d)"
    (
      trap 'rm -rf "$seed_dir"' EXIT
      printf 'instance-id: %s-vm\nlocal-hostname: %s\n' "$vm_name" "$vm_name" > "$seed_dir/meta-data"
      cat > "$seed_dir/user-data" <<EOF
#cloud-config
users:
  - default
  - name: builder
    groups: [$sudo_group]
    shell: /bin/bash
    sudo: ALL=(ALL) NOPASSWD:ALL
    lock_passwd: false
    plain_text_passwd: builder
    ssh_authorized_keys:
EOF
      printf '      - %s\n' "$(ssh-keygen -y -f "$key")" >> "$seed_dir/user-data"
      cat >> "$seed_dir/user-data" <<EOF
ssh_pwauth: false
chpasswd:
  expire: false
runcmd:
  - [systemctl, enable, --now, $ssh_service]
EOF
      xorriso -as mkisofs -quiet -output "$seed_dir/seed.iso" -volid cidata -joliet -rock \
        "$seed_dir/user-data" "$seed_dir/meta-data"
      mv "$seed_dir/seed.iso" "$seed"
    )
  fi
)

run_vm() {
  local -a display_args
  case "$*" in
    '') display_args=(-display none) ;;
    --gui)
      display_args=(-display "${VM_DISPLAY:-sdl,gl=on}" -vga none
        -device "${VM_GPU:-virtio-vga-gl,blob=on,venus=on,hostmem=${VM_HOSTMEM:-1G}}"
        -device virtio-keyboard-pci -device virtio-mouse-pci)
      ;;
    *) usage >&2; return 2 ;;
  esac
  command -v qemu-system-x86_64 >/dev/null || lava_die "missing host tool: qemu-system-x86_64"
  if [[ ! -f $disk || ! -f $seed || ! -f $uefi_vars || ! -f $key ]]; then
    init_vm
  fi
  find_firmware
  local accel=tcg cpu=max
  if [[ -r /dev/kvm && -w /dev/kvm ]]; then
    accel=kvm
    cpu=host
  fi
  lava_info "booting $guest_label. SSH will be available on 127.0.0.1:$ssh_port"
  exec qemu-system-x86_64 \
    -name "$vm_name" -machine "q35,accel=$accel" -cpu "$cpu" \
    -smp "${VM_CPUS:-8}" -m "${VM_MEMORY:-12288}" \
    -drive "if=pflash,format=raw,readonly=on,file=$ovmf_code" \
    -drive "if=pflash,format=raw,file=$uefi_vars" \
    -drive "if=virtio,format=qcow2,file=$disk" \
    -drive "if=virtio,format=raw,readonly=on,file=$seed" \
    -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$ssh_port-:22" \
    -device virtio-net-pci,netdev=net0 "${display_args[@]}" -serial mon:stdio
}

vm_ssh() {
  [[ -f $key ]] || lava_die "run $launcher run first"
  ssh -i "$key" -o IdentitiesOnly=yes -o BatchMode=yes -o ConnectTimeout=5 \
    -o StrictHostKeyChecking=accept-new -o "UserKnownHostsFile=$vm_dir/known_hosts" \
    -p "$ssh_port" builder@127.0.0.1 "$@"
}

copy_source() (
  cd "$LAVA_ROOT"
  local submodules archive file
  submodules="$(git submodule status --recursive)"
  if grep -q '^-' <<<"$submodules"; then
    lava_die "initialise the source submodules with git -c url.https://github.com/.insteadOf=git@github.com: submodule update --init --recursive"
  fi
  archive="$(mktemp)"
  trap 'rm -f "$archive"' EXIT
  git ls-files -z --recurse-submodules --deduplicate | while IFS= read -r -d '' file; do
    if [[ -f $file || -L $file ]]; then
      printf '%s\0' "$file"
    fi
  done | tar -cf "$archive" --null --no-recursion -T -
  lava_info "copying the local source checkout to ~/LavaUI in the $guest_label VM"
  vm_ssh 'set -eu
    staging="$(mktemp -d "$HOME/.lava-source.XXXXXX")"
    trap '"'"'rm -rf "$staging"'"'"' EXIT
    tar -xf - -C "$staging"
    mv -T "$staging" "$HOME/LavaUI"
  ' < "$archive"
)

check_vm() {
  local status
  if vm_ssh 'test -f "$HOME/LavaUI/scripts/bootstrap.sh"'; then
    lava_info "using the existing checkout at ~/LavaUI in the $guest_label VM"
  else
    status=$?
    [[ $status -eq 1 ]] || return "$status"
    copy_source
  fi
  vm_ssh 'set -euo pipefail
    cd "$HOME/LavaUI"
    exec 9>"$HOME/.lava-vm-check.lock"
    flock -n 9 || { echo "A VM check is already running." >&2; exit 1; }
    { ./scripts/bootstrap.sh --yes && meson test -C build-release --print-errorlogs; } 2>&1 | tee "$HOME/vm-check.log"
  '
}

usage() {
  cat <<EOF
Usage: $launcher {init|run [--gui]|ssh [command ...]|check}
  init   Prepare the $guest_label cloud disk and SSH key.
  run    Boot the VM in this terminal, preparing it on first use.
         Add --gui for a QEMU window with VirtIO GPU graphics.
  ssh    Open a shell or run a command in the guest.
  check  Build LavaUI and run the Meson tests in the guest.

VM_${distro^^}_DIR defaults to .vm/$distro in the repository.
VM_${distro^^}_PORT defaults to $default_ssh_port.
VM_CPUS and VM_MEMORY set guest resources.
EOF
}

case "${1:-}" in
  init) init_vm ;;
  run) shift; run_vm "$@" ;;
  ssh) shift; vm_ssh "$@" ;;
  check) check_vm ;;
  -h|--help|help) usage ;;
  *) usage >&2; exit 2 ;;
esac
