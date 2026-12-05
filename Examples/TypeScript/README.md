# TypeScript Go for LavaEditor

This extension runs TypeScript 7's native language server for TypeScript,
JavaScript, TSX, and JSX. It supplies hover, go-to-definition, completion,
semantic tokens, and diagnostics through LavaEditor's LSP client.

The extension bundles TypeScript 7.0.2 with its standard libraries and notices.
The manifest starts the bundled `tsc --lsp --stdio` on the workspace machine.
[TypeScript 7 release announcement](https://devblogs.microsoft.com/typescript/announcing-typescript-7-0/)

Run `./install.sh` from an extracted bundle to install it offline. In a running
LavaEditor window, choose **Extensions → Reload Extensions**. For a remote folder,
also run the installer on the remote host under the account LavaEditor uses.
Choose a bundle that matches the host's OS and CPU.

## Build or install from this checkout

The installer fetches the pinned native npm package for the current platform.
Packaging supports Linux and macOS on x86-64 and ARM64.

```sh
./Examples/TypeScript/install.sh
```

To produce an archive you can copy to another machine of the same platform,
run `./Examples/TypeScript/package.sh typescript-extension.tar.gz`.
Set `TYPESCRIPT_TARBALL` to the matching native npm tarball to package offline.

## Use another TypeScript 7 installation

Choose **Editor → Open User Settings** and add a `typescript-go` entry under
the top-level `lsp.servers`. For example, this uses a project-local
TypeScript 7 installation.

```json
{
  "lsp": {
    "servers": {
      "typescript-go": {
        "command": ["/path/to/project/node_modules/.bin/tsc", "--lsp", "--stdio"],
        "languages": ["typescript", "typescriptreact", "javascript", "javascriptreact"],
        "rootMarkers": ["tsconfig.json", "jsconfig.json", ".git"]
      }
    }
  }
}
```
