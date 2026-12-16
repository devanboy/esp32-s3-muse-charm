# ============================================================================
# Tailscale Funnel 設定（家機 PC，PowerShell）
# Relay 綁 127.0.0.1:8788，對外靠 Funnel 的 HTTPS 入口。
# ============================================================================

# 1. 確認 tailscale 已登入且這台機器在 tailnet 內
tailscale status

# 2. 開啟 Funnel：把 8788 端口公開（全入口轉發到 127.0.0.1:8788）
tailscale funnel 8788 on

# 3. 確認 HTTPS 入口 URL（Pin 韌體的 RELAY_BASE_URL 就用這個）
tailscale funnel status
# 典型輸出：
#   https://<machine>.<tailnet>.ts.net  (funnel on  :8788)

# 4. 驗證公網可達
curl https://<machine>.<tailnet>.ts.net/healthz
# → {"ok":true,"version":"1.2.1","queue_depth":0}

# ----------------------------------------------------------------------------
# 注意：Tailscale Funnel 會「吃掉路徑前綴」——
#   公開 /pin/v1/hook-state 抵達 relay 時變成 /hook-state
#   公開 /healthz       抵達 relay 時變成 /
# relay.py 已為每個端點登記「有前綴＋無前綴」雙路由，兩種抵達形式都能路由。
# 新增端點時記得也补 add_url_rule 無前綴版，否則公網通、本機 curl 404。
#
# 关闭 Funnel：tailscale funnel 8788 off
# ============================================================================