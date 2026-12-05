# NPIDL for LavaEditor

Open `.npidl` files for syntax highlighting and brace indentation. The native
`npidl --lsp` server provides hover, definitions, semantic tokens,
and diagnostics through LavaEditor.

The manifest defaults to `/usr/local/bin/npidl`. For a remote folder, the configured
executable path must exist on the remote host.

## Install

Run this from the repository root to install it.

```sh
./Examples/NPIDL/install.sh
```

In a running LavaEditor window, use **Extensions → Reload Extensions** and open
a `.npidl` file.

## Set the executable

For a different default, choose **Editor → Open User Settings** and add this
entry to `lsp.servers` in `editor.json`. The `npidl` entry supplies the complete
server definition, so include its arguments, language and root marker.

```json
{
  "lsp": {
    "servers": {
      "npidl": {
        "command": ["/path/to/npidl", "--lsp"],
        "languages": ["npidl"],
        "rootMarkers": [".git"]
      }
    }
  }
}
```

To use a different executable in one workspace, register it in the user file
under a second name, such as `npidl-dev`, with `"enabled": false`.

```json
{
  "lsp": {
    "servers": {
      "npidl-dev": {
        "command": ["/home/nikita/projects/nprpc/.build_relwith_debinfo/npidl/npidl", "--lsp"],
        "languages": ["npidl"],
        "rootMarkers": [".git"],
        "enabled": false
      }
    }
  }
}
```

In that workspace, choose **Editor → Open Folder Settings** and enable it in
`.lava/settings.json`. If you also defined `npidl` in user settings, add
`"npidl": { "enabled": false }` beside `npidl-dev` in this file.

```json
{
  "lsp": {
    "servers": {
      "npidl-dev": { "enabled": true }
    }
  }
}
```

LavaEditor takes executable commands from the installed manifest or user
settings. Folder settings can enable a server you registered in user settings.
