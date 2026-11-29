#!/bin/bash
set -euo pipefail

APP_NAME="blt_hsm"
INSTALL_PATH="/usr/local/bin/$APP_NAME"
SERVICE_PATH="/etc/systemd/system/$APP_NAME.service"

echo "=== 1. 停止既有服務（若存在） ==="
sudo systemctl stop "$APP_NAME" 2>/dev/null || true

echo "=== 2. 使用 Makefile 編譯程式 ==="
make clean
make

echo "=== 3. 安裝執行檔到 $INSTALL_PATH ==="
sudo cp "$APP_NAME" "$INSTALL_PATH"
sudo chmod +x "$INSTALL_PATH"

echo "=== 4. 安裝 systemd service ==="
sudo bash -c "cat > $SERVICE_PATH" <<EOF
[Unit]
Description=Bluetooth RFCOMM HSM Daemon
After=bluetooth.service

[Service]
ExecStart=$INSTALL_PATH
Restart=always
User=root
Group=root
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
EOF

echo "=== 5. 重新載入並啟動服務 ==="
sudo systemctl daemon-reload
sudo systemctl enable "$APP_NAME"
sudo systemctl restart "$APP_NAME"

echo "=== 6. 確認服務狀態 ==="
systemctl is-active "$APP_NAME"
echo "完成！可使用以下指令追蹤 log："
echo "  journalctl -u $APP_NAME -f"
