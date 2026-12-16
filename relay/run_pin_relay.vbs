' ============================================================================
' pin_relay 常駐啟動器（無視窗）— 由 Windows 排程每 5 分鐘叫一次。
' relay.py 內建 port 鎖：8788 已被佔用時 log "port busy" 後自己退出，
' 所以排程重覆觸發無害。
'
' 使用前修改下方兩個路徑：
'   RELAY_DIR — relay.py 所在目錄
'   PYTHON   — 你的 Python 直連（含 flask / faster-whisper / edge-tts）
' ============================================================================
Dim sh, cmd
Set sh = CreateObject("WScript.Shell")

Const RELAY_DIR = "C:\Path\To\esp32-s3-muse-charm\relay"
Const PYTHON    = "C:\Path\To\your\venv\Scripts\python.exe"

cmd = "cmd /c cd /d " & RELAY_DIR _
    & " && set PYTHONIOENCODING=utf-8" _
    & " && """ & PYTHON & """ relay.py >> relay_boot.log 2>&1"
sh.Run cmd, 0, False