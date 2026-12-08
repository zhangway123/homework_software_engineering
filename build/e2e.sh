#!/usr/bin/env bash
# 端到端测试：走 HTTP 接口验证鉴权、发布、交易、托管、退货全流程。
# 需要先启动服务（默认 8099），并保留默认预置管理员 admin/admin1234。
set -u
BASE="http://127.0.0.1:8099"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
BUYER="$TMP/buyer.jar"; SELLER="$TMP/seller.jar"; ADMIN="$TMP/admin.jar"

fail=0
check() { # check <desc> <json> <needle>
  if echo "$2" | grep -q "$3"; then echo "ok   $1"; else echo "FAIL $1 -> $2"; fail=1; fi
}

http_code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
post() { # post <jar> <path> <body>
  curl -s -b "$1" -c "$1" -H 'Content-Type: application/json' -d "$3" "$BASE$2"
}
login() { post "$1" /api/login "{\"username\":\"$2\",\"password\":\"$3\"}" > /dev/null; }

# --- 账号：管理员由系统预置，买家/卖家由管理员后台创建 ---
login "$ADMIN" admin admin1234
check "管理员登录" "$(curl -s -b "$ADMIN" $BASE/api/me)" '"username":"admin"'
check "未登录读接口返回 401" "$(http_code $BASE/api/orders)" '401'

post "$ADMIN" /api/dev/account '{"username":"e2buyer","password":"passw0rd","role":1}' > /dev/null
post "$ADMIN" /api/dev/account '{"username":"e2seller","password":"passw0rd","role":2}' > /dev/null
login "$BUYER" e2buyer passw0rd
login "$SELLER" e2seller passw0rd
check "买家登录" "$(curl -s -b "$BUYER" $BASE/api/me)" '"username":"e2buyer"'
check "买家不能创建管理员" \
  "$(post "$BUYER" /api/dev/account '{"username":"e2hack","password":"passw0rd","role":4}')" '"code":3'

# --- 卖家建商品并发布 ---
PID=$(post "$SELLER" /api/products '{}' | sed 's/.*"productId":\([0-9]*\).*/\1/')
VER=$(curl -s -b "$SELLER" $BASE/api/products | sed 's/},{/}\n{/g' | grep "\"id\":$PID," | sed 's/.*"version":\([0-9]*\).*/\1/')
post "$SELLER" /api/products/draft "{\"productId\":$PID,\"title\":\"e2e\",\"description\":\"d\",\"category\":\"c\",\"price\":100,\"remaining\":3,\"version\":$VER}" > /dev/null
VER=$(curl -s -b "$SELLER" $BASE/api/products | sed 's/},{/}\n{/g' | grep "\"id\":$PID," | sed 's/.*"version":\([0-9]*\).*/\1/')
RID=$(post "$SELLER" /api/products/submit "{\"productId\":$PID,\"version\":$VER}" | sed 's/.*"reviewApplicationId":\([0-9]*\).*/\1/')
check "管理员审核通过" "$(post "$ADMIN" /api/review "{\"reviewApplicationId\":$RID,\"approval\":true,\"reason\":\"\"}")" '"ok":true'

# --- 买家充值、预约；卖家确认；买家付款 ---
post "$BUYER" /api/account/recharge '{"amount":1000}' > /dev/null
RES=$(post "$BUYER" /api/reservations "{\"productId\":$PID,\"amount\":1}" | sed 's/.*"reservationId":\([0-9]*\).*/\1/')
RVER=$(curl -s -b "$SELLER" $BASE/api/reservations | sed 's/},{/}\n{/g' | grep "\"id\":$RES," | sed 's/.*"version":\([0-9]*\).*/\1/')
post "$SELLER" /api/reservations/confirm "{\"reservationId\":$RES,\"changedPrice\":-1,\"version\":$RVER}" > /dev/null
RVER=$(curl -s -b "$BUYER" $BASE/api/reservations | sed 's/},{/}\n{/g' | grep "\"id\":$RES," | sed 's/.*"version":\([0-9]*\).*/\1/')
ORDER=$(post "$BUYER" /api/reservations/buy "{\"reservationId\":$RES,\"version\":$RVER}" | sed 's/.*"orderId":\([0-9]*\).*/\1/')
check "付款生成托管" "$(curl -s -b "$ADMIN" $BASE/api/escrow)" '"balance":100'
check "买家无权读平台托管总额" "$(http_code -b "$BUYER" $BASE/api/escrow)" '403'

# --- 越权：买家不能发货 ---
check "买家发货被拒" "$(post "$BUYER" /api/orders/ship "{\"orderId\":$ORDER}")" '"code":3'
# --- 卖家发货，买家确认收货 ---
check "卖家发货" "$(post "$SELLER" /api/orders/ship "{\"orderId\":$ORDER}")" '"ok":true'
check "买家重复收货前状态错误" "$(post "$BUYER" /api/orders/receipt "{\"orderId\":999}")" '"code":4'
check "买家确认收货" "$(post "$BUYER" /api/orders/receipt "{\"orderId\":$ORDER}")" '"ok":true'
check "托管已清零" "$(curl -s -b "$ADMIN" $BASE/api/escrow)" '"balance":0'
check "订单变为 Completed" "$(curl -s -b "$BUYER" $BASE/api/orders)" '"status":3'

# --- 第二条订单走退货流程 ---
RES2=$(post "$BUYER" /api/reservations "{\"productId\":$PID,\"amount\":1}" | sed 's/.*"reservationId":\([0-9]*\).*/\1/')
RVER=$(curl -s -b "$SELLER" $BASE/api/reservations | sed 's/},{/}\n{/g' | grep "\"id\":$RES2," | sed 's/.*"version":\([0-9]*\).*/\1/')
post "$SELLER" /api/reservations/confirm "{\"reservationId\":$RES2,\"changedPrice\":-1,\"version\":$RVER}" > /dev/null
RVER=$(curl -s -b "$BUYER" $BASE/api/reservations | sed 's/},{/}\n{/g' | grep "\"id\":$RES2," | sed 's/.*"version":\([0-9]*\).*/\1/')
ORDER2=$(post "$BUYER" /api/reservations/buy "{\"reservationId\":$RES2,\"version\":$RVER}" | sed 's/.*"orderId":\([0-9]*\).*/\1/')
post "$SELLER" /api/orders/ship "{\"orderId\":$ORDER2}" > /dev/null

check "买家申请退货" "$(post "$BUYER" /api/returns "{\"orderId\":$ORDER2,\"reason\":\"坏了\"}")" '"ok":true'
RET=$(curl -s -b "$BUYER" $BASE/api/returns | sed 's/.*"id":\([0-9]*\),"orderId".*/\1/')
check "非管理员审核被拒" "$(post "$BUYER" /api/returns/review "{\"returnId\":$RET,\"approval\":true}")" '"code":3'
check "驳回无理由被拒" "$(post "$ADMIN" /api/returns/review "{\"returnId\":$RET,\"approval\":false,\"reason\":\"\"}")" '"code":1'
check "管理员通过退货" "$(post "$ADMIN" /api/returns/review "{\"returnId\":$RET,\"approval\":true,\"reason\":\"同意\"}")" '"ok":true'
check "买家填快递单号" "$(post "$BUYER" /api/returns/delivered "{\"returnId\":$RET,\"trackingNo\":\"SF1\"}")" '"ok":true'
check "未确认送达时卖家不能收货" "$(post "$SELLER" /api/returns/received "{\"returnId\":$RET}")" '"code":5'
check "管理员确认送达" "$(post "$ADMIN" /api/returns/arrival "{\"returnId\":$RET}")" '"ok":true'
check "卖家确认收到" "$(post "$SELLER" /api/returns/received "{\"returnId\":$RET}")" '"ok":true'
check "退款后托管归零" "$(curl -s -b "$ADMIN" $BASE/api/escrow)" '"balance":0'
check "订单变为 Returned" "$(curl -s -b "$BUYER" $BASE/api/orders)" '"status":5'
check "退货状态 Refunded" "$(curl -s -b "$BUYER" $BASE/api/returns)" '"status":5'
check "买家余额 900（第二单已退款）" "$(curl -s -b "$BUYER" $BASE/api/me)" '"balance":900'
check "卖家余额为 100（第一单）" "$(curl -s -b "$SELLER" $BASE/api/me)" '"balance":100'

# --- 通知与审计 ---
check "卖家收到发布通知" "$(curl -s -b "$SELLER" $BASE/api/notifications)" '"type":0'
check "管理员可读审计" "$(curl -s -b "$ADMIN" $BASE/api/audit)" '"action":"review_approve'
check "买家不可读审计" "$(http_code -b "$BUYER" $BASE/api/audit)" '403'

exit $fail
