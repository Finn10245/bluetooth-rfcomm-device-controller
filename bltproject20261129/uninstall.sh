#!/bin/bash
set -euo pipefail

APP_NAME="blt_hsm"
INSTALL_PATH="/usr/local/bin/$APP_NAME"
SERVICE_PATH="/etc/systemd/system/$APP_NAME.service"

echo "=== 1. 停止並停用服務 ==="
sudo systemctl stop "$APP_NAME" 2>/dev/null || true
sudo systemctl disable "$APP_NAME" 2>/dev/null || true

echo "=== 2. 刪除 systemd service ==="
if [ -f "$SERVICE_PATH" ]; then
    sudo rm "$SERVICE_PATH"
    echo "已刪除 $SERVICE_PATH"
else
    echo "找不到 $SERVICE_PATH"
fi

echo "=== 3. 刪除執行檔 ==="
if [ -f "$INSTALL_PATH" ]; then
    sudo rm "$INSTALL_PATH"
    echo "已刪除 $INSTALL_PATH"
else
    echo "找不到 $INSTALL_PATH"
fi

echo "=== 4. 重新載入 systemd ==="
sudo systemctl daemon-reload

echo "=== 5. 確認服務是否已移除 ==="
if ! systemctl cat "$APP_NAME" >/dev/null 2>&1; then
    echo "服務已完全移除"
else
    echo "⚠ 服務定義仍存在，請執行：systemctl status $APP_NAME"
fi

echo "=== 解除安裝完成 ==="
