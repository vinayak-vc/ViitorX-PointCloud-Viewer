# Releasing ViitorX PointCloud Viewer

1. **Build the single-file static executable**
   ```bat
   build-static.bat
   ```
   This produces `build-static\Release\ViitorXPCViewer_vNNNNN.exe` (and bumps `VERSION`).

2. **Sign the update manifest** (with the publisher's ECDSA P-256 private key; never commit the key):
   ```powershell
   python scripts/release/sign_update.py `
     --exe build-static\Release\ViitorXPCViewer_v10228.exe `
     --version 1.0.228 `
     --channel prerelease `
     --notes "Short summary of changes" `
     --key C:\path\to\publisher-private.pem
   ```
   This writes `update.json` and `update.json.sig` next to the `.exe`.

3. **Upload to GitHub Releases** (`vinayak-vc/ViitorX-PointCloud-Viewer`, tag `v1.0.228`):
   Upload all three assets:
   - `ViitorXPCViewer_v10228.exe`
   - `update.json`
   - `update.json.sig`
