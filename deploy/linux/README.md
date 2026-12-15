# Linux desktop package files

Installed by a `-DFN_LINUX_PACKAGE=ON` build (see the option in the root
`CMakeLists.txt`):

| File | Installed to |
|---|---|
| `com.halfbrick.fruitninja.desktop` | `share/applications/` |
| `com.halfbrick.fruitninja.metainfo.xml` | `share/metainfo/` |
| `src/platform/emscripten/icons/icon-<N>.png` | `share/icons/hicolor/<N>x<N>/apps/com.halfbrick.fruitninja.png` |

The executable goes to `bin/fruit-ninja` and the staged game data to
`share/fruit-ninja/Data`, which is the path compiled into the binary.

```
cmake -G Ninja -B build/linux-pkg -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/usr -DFN_LINUX_PACKAGE=ON -DFN_BUILD_TESTS=OFF
cmake --build build/linux-pkg
DESTDIR=$PWD/dist/linux cmake --install build/linux-pkg --component fruitninja
```

Always install with `--component fruitninja`; a plain install also runs the
bundled dependencies' install rules, and libwebp's fails.

The Flatpak build is in [`../flatpak/`](../flatpak/README.md).
