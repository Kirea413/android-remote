// relay v2: VPS 上の公開窓口 (アカウント制)。
//
//	relay serve   ログイン受付 (HTTPS) + データ中継 (TCP / WebSocket)
//	relay adduser <name>   管理者がアカウントを発行/更新
//	relay deluser <name>
//	relay listusers
//
// 接続の流れ:
//  1. クライアントが POST /login (JSON: username/password) → セッショントークン
//  2. データ接続 (TCP か WebSocket) の先頭でトークンを提示 → 家側ブリッジへ素通し
//
// セッションはメモリ上のみ (再起動で全員ログアウト)。有効期限 12 時間。
package main

import (
	"bufio"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"
)

// ---------- セッション ----------

type session struct {
	user   string
	expiry time.Time
}

type sessionStore struct {
	mu sync.Mutex
	m  map[string]session
}

func (s *sessionStore) issue(user string) string {
	b := make([]byte, 32)
	rand.Read(b)
	tok := hex.EncodeToString(b)
	s.mu.Lock()
	s.m[tok] = session{user: user, expiry: time.Now().Add(12 * time.Hour)}
	s.mu.Unlock()
	return tok
}

func (s *sessionStore) validate(tok string) (string, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	sess, ok := s.m[tok]
	if !ok {
		return "", false
	}
	if time.Now().After(sess.expiry) {
		delete(s.m, tok)
		return "", false
	}
	return sess.user, true
}

// revokeUser はそのユーザーのセッションを全部失効させる (アカウント削除時)。
func (s *sessionStore) revokeUser(user string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for tok, sess := range s.m {
		if sess.user == user {
			delete(s.m, tok)
		}
	}
}

// ---------- 管理者と排他ロック ----------

// adminUser が管理者。管理者はユーザー作成/削除、利用中のセッションへの
// 割り込み (キック)、利用権の他ユーザーへの移譲ができる。
// 管理者ユーザー名は環境変数 AR_ADMIN_USER で指定する (既定は "admin")。
// 運用中の実アカウント名をソースに埋め込まないための措置。
var adminUser = func() string {
	if v := os.Getenv("AR_ADMIN_USER"); v != "" {
		return v
	}
	return "admin"
}()

func isAdmin(user string) bool { return user == adminUser }

// 実効権限: "admin" / "user" (操作可) / "viewer" (閲覧のみ)
func (s *server) effectiveRole(user string) string {
	if isAdmin(user) {
		return "admin"
	}
	return s.users.roleOf(user)
}

func (s *server) isViewer(user string) bool { return s.effectiveRole(user) == "viewer" }

// 端末に対する実効許可: "operator" (操作可) / "viewer" (閲覧のみ) / "none" (アクセス不可)
// 管理者は全端末 operator。一般ユーザーは端末ごとの許可が要り、
// ロール "viewer" の人は operator 許可があっても viewer が上限。
func (s *server) devicePerm(user, serial string) string {
	if isAdmin(user) {
		return "operator"
	}
	p := s.users.devicePerm(user, serial)
	if p == "" {
		return "none"
	}
	if p == "operator" && s.users.roleOf(user) == "viewer" {
		return "viewer"
	}
	return p
}

type grant struct {
	user   string
	expiry time.Time
}

type deviceLock struct {
	owner string
	since time.Time
	conns map[int64]func() // connID -> 閉じる関数 (未登録は nil)
}

// lockManager は端末ごとの排他ロック。
// 1台の端末を使えるのは同時に1ユーザーだけ (映像+操作の2本は同じ
// ユーザーなら共有できる)。管理者が移譲すると、その端末は移譲先の
// ユーザーだけが次に使える (予約は10分で失効)。
type lockManager struct {
	mu     sync.Mutex
	locks  map[string]*deviceLock
	grants map[string]grant
	nextID int64
}

func newLockManager() *lockManager {
	return &lockManager{locks: map[string]*deviceLock{}, grants: map[string]grant{}}
}

// acquire はロックを取る。取れなければ (0, 現在の保持者 or 予約者, false)。
// force は管理者専用: 他ユーザーの接続を切って割り込む。
func (lm *lockManager) acquire(user, device string, force bool) (int64, string, bool) {
	lm.mu.Lock()
	defer lm.mu.Unlock()
	now := time.Now()
	if g, ok := lm.grants[device]; ok {
		if now.After(g.expiry) {
			delete(lm.grants, device)
		} else if g.user != user && !isAdmin(user) {
			if lk, held := lm.locks[device]; held {
				return 0, lk.owner, false
			}
			return 0, g.user, false
		}
	}
	var toClose []func()
	if lk, held := lm.locks[device]; held && lk.owner != user {
		if !(force && isAdmin(user)) {
			return 0, lk.owner, false
		}
		// 管理者の割り込み: 既存接続を全部切る
		for _, fn := range lk.conns {
			if fn != nil {
				toClose = append(toClose, fn)
			}
		}
		delete(lm.locks, device)
		log.Printf("lock: 管理者が %q の利用 (device=%q) に割り込みました", lk.owner, device)
	}
	lk, held := lm.locks[device]
	if !held {
		lk = &deviceLock{owner: user, since: now, conns: map[int64]func(){}}
		lm.locks[device] = lk
		// 自分宛の予約は取得した時点で消費する
		if g, ok := lm.grants[device]; ok && g.user == user {
			delete(lm.grants, device)
		}
	}
	lm.nextID++
	id := lm.nextID
	lk.conns[id] = nil
	// ロックの外で閉じたいが、割り込みの即時性のため閉じる関数だけは
	// ここで呼ぶ (net.Conn.Close は短時間で戻る)。
	for _, fn := range toClose {
		fn()
	}
	return id, "", true
}

func (lm *lockManager) setCloser(device string, id int64, fn func()) {
	lm.mu.Lock()
	defer lm.mu.Unlock()
	if lk, ok := lm.locks[device]; ok {
		if _, exists := lk.conns[id]; exists {
			lk.conns[id] = fn
		}
	}
}

func (lm *lockManager) release(device string, id int64) {
	lm.mu.Lock()
	defer lm.mu.Unlock()
	lk, ok := lm.locks[device]
	if !ok {
		return
	}
	delete(lk.conns, id)
	if len(lk.conns) == 0 {
		delete(lm.locks, device)
	}
}

// kick は device の利用中接続を全部切る。切った保持者を返す (無ければ "")。
func (lm *lockManager) kick(device string) string {
	lm.mu.Lock()
	lk, ok := lm.locks[device]
	if !ok {
		lm.mu.Unlock()
		return ""
	}
	owner := lk.owner
	var fns []func()
	for _, fn := range lk.conns {
		if fn != nil {
			fns = append(fns, fn)
		}
	}
	delete(lm.locks, device)
	lm.mu.Unlock()
	for _, fn := range fns {
		fn()
	}
	return owner
}

// kickUser はそのユーザーの全端末の接続を切る (アカウント削除時)。
func (lm *lockManager) kickUser(user string) {
	lm.mu.Lock()
	var fns []func()
	for dev, lk := range lm.locks {
		if lk.owner == user {
			for _, fn := range lk.conns {
				if fn != nil {
					fns = append(fns, fn)
				}
			}
			delete(lm.locks, dev)
		}
	}
	lm.mu.Unlock()
	for _, fn := range fns {
		fn()
	}
}

// transfer は現在の利用者を切り、device の次の利用権を to へ移す。
func (lm *lockManager) transfer(device, to string) string {
	kicked := lm.kick(device)
	lm.mu.Lock()
	lm.grants[device] = grant{user: to, expiry: time.Now().Add(10 * time.Minute)}
	lm.mu.Unlock()
	return kicked
}

type lockStatus struct {
	Device string `json:"device"`
	Owner  string `json:"owner,omitempty"`
	Since  string `json:"since,omitempty"`
	Grant  string `json:"grant,omitempty"` // 移譲予約先 (あれば)
}

func (lm *lockManager) status() []lockStatus {
	lm.mu.Lock()
	defer lm.mu.Unlock()
	out := []lockStatus{}
	seen := map[string]bool{}
	for dev, lk := range lm.locks {
		st := lockStatus{Device: dev, Owner: lk.owner, Since: lk.since.Format(time.RFC3339)}
		if g, ok := lm.grants[dev]; ok && time.Now().Before(g.expiry) {
			st.Grant = g.user
		}
		out = append(out, st)
		seen[dev] = true
	}
	for dev, g := range lm.grants {
		if !seen[dev] && time.Now().Before(g.expiry) {
			out = append(out, lockStatus{Device: dev, Grant: g.user})
		}
	}
	return out
}

// ---------- サーバー ----------

type prevEntry struct {
	png []byte
	at  time.Time
}

type server struct {
	users    *userStore
	sessions *sessionStore
	locks    *lockManager
	target   string
	failMu   sync.Mutex
	failures map[string][]time.Time // IP -> 直近のログイン失敗時刻
	devMu    sync.Mutex
	devCache []byte
	devAt    time.Time
	prevMu   sync.Mutex
	prevCache map[string]prevEntry
	pairMu   sync.Mutex
	pairWait map[string]time.Time // 端末シリアル -> 映像接続がペア待ちになった時刻
}

// 端末ごとに接続の役割 (video / control) を割り当てる。
// クライアントは映像→操作の順に2本張るが、中継を挟むと到着順が
// 入れ替わることがあるため、ここで順序を固定してブリッジへ伝える。
// ペア待ちが10秒以上古い場合は片肺セッションの残りとみなし、
// 次の接続を映像として扱い直す。
func (s *server) nextRole(device string) string {
	s.pairMu.Lock()
	defer s.pairMu.Unlock()
	if s.pairWait == nil {
		s.pairWait = make(map[string]time.Time)
	}
	if t, ok := s.pairWait[device]; ok && time.Since(t) < 10*time.Second {
		delete(s.pairWait, device)
		return "control"
	}
	s.pairWait[device] = time.Now()
	return "video"
}

func (s *server) loginRateLimited(ip string) bool {
	s.failMu.Lock()
	defer s.failMu.Unlock()
	now := time.Now()
	var recent []time.Time
	for _, t := range s.failures[ip] {
		if now.Sub(t) < time.Minute {
			recent = append(recent, t)
		}
	}
	s.failures[ip] = recent
	return len(recent) >= 10
}

func (s *server) noteLoginFailure(ip string) {
	s.failMu.Lock()
	s.failures[ip] = append(s.failures[ip], time.Now())
	s.failMu.Unlock()
}

func (s *server) handleLogin(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	ip, _, _ := net.SplitHostPort(r.RemoteAddr)
	if s.loginRateLimited(ip) {
		http.Error(w, "too many attempts", http.StatusTooManyRequests)
		return
	}
	var req struct {
		Username string `json:"username"`
		Password string `json:"password"`
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
	if err != nil || json.Unmarshal(body, &req) != nil {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	if !s.users.verify(req.Username, req.Password) {
		s.noteLoginFailure(ip)
		time.Sleep(500 * time.Millisecond)
		http.Error(w, "invalid credentials", http.StatusUnauthorized)
		log.Printf("login: %s user=%q 失敗", ip, req.Username)
		return
	}
	tok := s.sessions.issue(req.Username)
	log.Printf("login: %s user=%q 成功", ip, req.Username)
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(map[string]any{
		"token": tok, "user": req.Username, "admin": isAdmin(req.Username),
		"role": s.effectiveRole(req.Username),
		"devices": s.users.devicePerms(req.Username),
	})
}

// ---------- 管理API / セッションAPI ----------

func (s *server) bearerUser(r *http.Request) (string, bool) {
	tok := strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer ")
	if tok == "" || tok == r.Header.Get("Authorization") {
		return "", false
	}
	return s.sessions.validate(tok)
}

func writeJSON(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(v)
}

// GET /me -> 自分のユーザー名と管理者かどうか
func (s *server) handleMe(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	writeJSON(w, map[string]any{
		"user": user, "admin": isAdmin(user), "role": s.effectiveRole(user),
		"devices": s.users.devicePerms(user),
	})
}

// POST /me/password {currentPassword, newPassword} -> 自分のパスワード変更
func (s *server) handleMePassword(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	var req struct {
		CurrentPassword string `json:"currentPassword"`
		NewPassword     string `json:"newPassword"`
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
	if err != nil || json.Unmarshal(body, &req) != nil {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	if len(req.NewPassword) < 8 {
		http.Error(w, "パスワードは8文字以上", http.StatusBadRequest)
		return
	}
	if !s.users.verify(user, req.CurrentPassword) {
		http.Error(w, "現在のパスワードが違います", http.StatusUnauthorized)
		return
	}
	if _, err := s.users.updatePassword(user, req.NewPassword); err != nil {
		http.Error(w, "save failed", http.StatusInternalServerError)
		return
	}
	log.Printf("password: user=%q が自分のパスワードを変更", user)
	writeJSON(w, map[string]any{"ok": true})
}

// GET /session -> 現在の利用状況 (全ユーザー分)。誰でも認証済みなら見られる。
func (s *server) handleSessionStatus(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.bearerUser(r); !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	writeJSON(w, map[string]any{"locks": s.locks.status(), "adminUser": adminUser})
}

func validUsername(name string) bool {
	if len(name) < 1 || len(name) > 32 {
		return false
	}
	for _, ch := range name {
		ok := ch >= 'a' && ch <= 'z' || ch >= 'A' && ch <= 'Z' ||
			ch >= '0' && ch <= '9' || ch == '_' || ch == '-' || ch == '.'
		if !ok {
			return false
		}
	}
	return true
}

// ユーザー名 -> 実効権限 の対応表 (GET /admin/users の "roles")
func (s *server) rolesMap() map[string]string {
	out := map[string]string{}
	for _, n := range s.users.names() {
		out[n] = s.effectiveRole(n)
	}
	return out
}

// ユーザー名 -> 端末ごとの許可 の対応表 (GET /admin/users の "devicePerms")
func (s *server) devicePermsMap() map[string]map[string]string {
	out := map[string]map[string]string{}
	for _, n := range s.users.names() {
		out[n] = s.users.devicePerms(n)
	}
	return out
}

// GET /admin/users -> 一覧 (users は名前配列、roles は権限の対応表)
// POST /admin/users {username, password?, role?} (管理者のみ)
//   - 新規作成: password 必須。role は "user" (操作可) / "viewer" (閲覧のみ)
//   - 既存ユーザー: password があればパスワードリセット (権限は維持)、
//     role があれば権限変更。両方指定も可。
func (s *server) handleAdminUsers(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	if !isAdmin(user) {
		http.Error(w, "admin only", http.StatusForbidden)
		return
	}
	switch r.Method {
	case http.MethodGet:
		writeJSON(w, map[string]any{"users": s.users.names(), "roles": s.rolesMap(), "devicePerms": s.devicePermsMap(), "adminUser": adminUser})
	case http.MethodPost:
		var req struct {
			Username    string            `json:"username"`
			Password    string            `json:"password"`
			Role        string            `json:"role"`
			DevicePerms map[string]string `json:"devicePerms"` // serial -> "viewer"/"operator"/"none"
		}
		body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
		if err != nil || json.Unmarshal(body, &req) != nil {
			http.Error(w, "bad request", http.StatusBadRequest)
			return
		}
		if !validUsername(req.Username) {
			http.Error(w, "ユーザー名は英数字と _-. のみ・32文字まで", http.StatusBadRequest)
			return
		}
		if req.Role != "" && req.Role != "user" && req.Role != "viewer" {
			http.Error(w, "role は user か viewer", http.StatusBadRequest)
			return
		}
		exists := s.users.exists(req.Username)
		if !exists && req.Password == "" {
			http.Error(w, "新規ユーザーはパスワード必須", http.StatusBadRequest)
			return
		}
		if req.Password != "" && len(req.Password) < 8 {
			http.Error(w, "パスワードは8文字以上", http.StatusBadRequest)
			return
		}
		if req.Password != "" {
			if err := s.users.setUser(req.Username, req.Password); err != nil {
				http.Error(w, "save failed", http.StatusInternalServerError)
				log.Printf("admin: user %q 作成/更新失敗: %v", req.Username, err)
				return
			}
		}
		if req.Role != "" {
			if _, err := s.users.setRole(req.Username, req.Role); err != nil {
				http.Error(w, "save failed", http.StatusInternalServerError)
				return
			}
		}
		for serial, perm := range req.DevicePerms {
			if perm != "viewer" && perm != "operator" && perm != "none" && perm != "" {
				http.Error(w, "devicePerms は viewer/operator/none", http.StatusBadRequest)
				return
			}
			if perm == "none" {
				perm = ""
			}
			if _, err := s.users.setDevicePerm(req.Username, serial, perm); err != nil {
				http.Error(w, "save failed", http.StatusInternalServerError)
				return
			}
		}
		log.Printf("admin: %q がユーザー %q を作成/更新 (pw=%v role=%q devperms=%d)", user, req.Username, req.Password != "", req.Role, len(req.DevicePerms))
		writeJSON(w, map[string]any{"ok": true, "users": s.users.names(), "roles": s.rolesMap(), "devicePerms": s.devicePermsMap()})
	default:
		http.Error(w, "GET or POST", http.StatusMethodNotAllowed)
	}
}

// POST /admin/users/delete {username} (管理者のみ、管理者自身は消せない)
func (s *server) handleAdminDeleteUser(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	if !isAdmin(user) {
		http.Error(w, "admin only", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	var req struct {
		Username string `json:"username"`
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
	if err != nil || json.Unmarshal(body, &req) != nil || req.Username == "" {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	if req.Username == adminUser {
		http.Error(w, "管理者アカウントは削除できません", http.StatusBadRequest)
		return
	}
	if err := s.users.deleteUser(req.Username); err != nil {
		http.Error(w, "save failed", http.StatusInternalServerError)
		return
	}
	s.sessions.revokeUser(req.Username)
	s.locks.kickUser(req.Username)
	log.Printf("admin: %q がユーザー %q を削除", user, req.Username)
	writeJSON(w, map[string]any{"ok": true, "users": s.users.names()})
}

type deviceReq struct {
	Device string `json:"device"`
	To     string `json:"to"`
}

// POST /admin/kick {device} (管理者のみ): 利用中の接続を切る
func (s *server) handleAdminKick(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	if !isAdmin(user) {
		http.Error(w, "admin only", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	var req deviceReq
	body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
	if err != nil || json.Unmarshal(body, &req) != nil || req.Device == "" {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	kicked := s.locks.kick(req.Device)
	log.Printf("admin: %q が device=%q をキック (保持者=%q)", user, req.Device, kicked)
	writeJSON(w, map[string]any{"ok": true, "kicked": kicked, "locks": s.locks.status()})
}

// POST /admin/transfer {device, to} (管理者のみ): 現在の利用者を切り、
// 次の利用権を to へ移す (to が次に接続するまで他ユーザーは使えない)
func (s *server) handleAdminTransfer(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	if !isAdmin(user) {
		http.Error(w, "admin only", http.StatusForbidden)
		return
	}
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	var req deviceReq
	body, err := io.ReadAll(io.LimitReader(r.Body, 4096))
	if err != nil || json.Unmarshal(body, &req) != nil || req.Device == "" || req.To == "" {
		http.Error(w, "bad request", http.StatusBadRequest)
		return
	}
	exists := false
	for _, n := range s.users.names() {
		if n == req.To {
			exists = true
		}
	}
	if !exists {
		http.Error(w, "移譲先のユーザーが存在しません", http.StatusBadRequest)
		return
	}
	kicked := s.locks.transfer(req.Device, req.To)
	log.Printf("admin: %q が device=%q の利用権を %q へ移譲 (切断=%q)", user, req.Device, req.To, kicked)
	writeJSON(w, map[string]any{"ok": true, "kicked": kicked, "locks": s.locks.status()})
}

func (s *server) dialHome() (net.Conn, error) {
	return net.DialTimeout("tcp", s.target, 5*time.Second)
}

// TCP データ接続: 先頭行 "SESSION <token> [<device>] [<role>] [<bitrate>] [<maxsize>] [force]"
// を検証してから中継。role はクライアントが宣言する ("video" / "control")。
// role "cmd" は one-shot のコマンド接続: SESSION 行のあとに1行 "ROTATE" を
// 受け、ブリッジへ "ROTATE <serial>" を送って1行の応答をそのまま返す。
// 端末への operator 許可が必須で、排他ロックは取らない (自分の使用中
// セッションに対しても実行できる。他ユーザーが使用中の端末は拒否)。
// 宣言が無い場合は nextRole で補う (旧クライアント互換)。
// bitrate / maxsize は画質パラメータ (省略時はブリッジの既定値)。
// force は管理者専用: 他ユーザーが利用中でも割り込んで接続する。
// 端末は同時に1ユーザーしか使えない (排他ロックで担保)。
func (s *server) handleTCP(client net.Conn) {
	defer client.Close()
	remote := client.RemoteAddr().String()
	client.SetReadDeadline(time.Now().Add(5 * time.Second))
	reader := bufio.NewReader(io.LimitReader(client, 4096))
	line, err := reader.ReadString('\n')
	if err != nil {
		return
	}
	parts := strings.Fields(line)
	if len(parts) < 2 || len(parts) > 8 || parts[0] != "SESSION" {
		log.Printf("tcp: %s 形式エラー", remote)
		return
	}
	user, ok := s.sessions.validate(parts[1])
	if !ok {
		log.Printf("tcp: %s セッション無効", remote)
		return
	}
	device := "-"
	role := ""
	br, ms := "-", "-"
	force := false
	audio := false
	if len(parts) >= 3 {
		device = parts[2]
	}
	if len(parts) >= 4 && (parts[3] == "video" || parts[3] == "control" || parts[3] == "adb" || parts[3] == "audio" || parts[3] == "cmd") {
		role = parts[3]
	}
	if len(parts) >= 5 && isPositiveInt(parts[4]) {
		br = parts[4]
	}
	if len(parts) >= 6 && isPositiveInt(parts[5]) {
		ms = parts[5]
	}
	// parts が短い行 (cmd 接続など) でも panic しないよう要素数を確認する
	if len(parts) > 6 {
		for _, extra := range parts[6:] {
			if extra == "force" {
				force = true
			}
			if extra == "audio" {
				audio = true
			}
		}
	}
	client.SetReadDeadline(time.Time{})
	if role == "" {
		role = s.nextRole(device)
	}
	// セッション系の拒否でも理由を1行返してから切る (cmd の cmdErr と同じ流儀)。
	// 無言で切るとクライアント側は「接続が切れた」等の汎用表示しかできず、
	// 権限不足なのか使用中なのかがユーザーに伝わらないため。
	// 映像接続ではネイティブクライアントが先頭バイト 'E' を見てこの行を拾う
	// (実ストリームの先頭バイトは 0x00 なので衝突しない)。
	// adb ロールだけは対象外: adb プロトコルに ERR 行を流すと adb 本体が
	// 壊れるため、従来通り無言で切る。
	sessErr := func(reason string) {
		if role == "adb" {
			return
		}
		client.SetWriteDeadline(time.Now().Add(3 * time.Second))
		io.WriteString(client, "ERR "+reason+"\n")
	}
	if device == "-" && !isAdmin(user) {
		device = s.firstPermittedDevice(user)
		if device == "" {
			log.Printf("tcp: %s user=%q アクセスできる端末がありません", remote, user)
			sessErr("アクセスできる端末がありません (管理者に許可をもらってください)")
			return
		}
	}
	perm := "operator"
	if device != "-" {
		perm = s.devicePerm(user, device)
	}
	if perm == "none" {
		log.Printf("tcp: %s user=%q device=%q へのアクセス権がありません", remote, user, device)
		sessErr("この端末へのアクセス権がありません (管理者に許可をもらってください)")
		return
	}
	if role == "control" && perm == "viewer" {
		log.Printf("tcp: %s user=%q は閲覧のみのため操作接続を拒否", remote, user)
		sessErr("閲覧のみの許可のため操作はできません")
		return
	}
	if role == "cmd" {
		// one-shot コマンド (画面回転)。操作可の許可が必須。
		// 排他ロックは取らないが、他ユーザーが使用中の端末には実行できない
		// (自分の使用中セッションに対しては実行できる)。
		// 拒否・失敗のときは "ERR <理由>" を1行返してから切る。
		// 無言で切るとクライアント側で「押しても無反応」に見えるため。
		cmdErr := func(reason string) {
			client.SetWriteDeadline(time.Now().Add(3 * time.Second))
			io.WriteString(client, "ERR "+reason+"\n")
		}
		if perm != "operator" {
			log.Printf("tcp: %s user=%q cmd には操作可の許可が必要です", remote, user)
			cmdErr("操作の許可がありません")
			return
		}
		// SESSION 行の次の1行がコマンド ("ROTATE")
		client.SetReadDeadline(time.Now().Add(5 * time.Second))
		cmdLine, err := reader.ReadString('\n')
		client.SetReadDeadline(time.Time{})
		if err != nil || strings.TrimSpace(cmdLine) != "ROTATE" {
			log.Printf("tcp: %s user=%q cmd の形式エラー", remote, user)
			cmdErr("コマンド形式が不正です")
			return
		}
		if device == "-" {
			// 端末未指定 (管理者) は利用可能な最初の端末にする
			devs := s.listDevices()
			device = ""
			for _, d := range devs {
				if d.State == "device" {
					device = d.Serial
					break
				}
			}
			if device == "" {
				log.Printf("tcp: %s user=%q cmd: 利用可能な端末がありません", remote, user)
				cmdErr("利用可能な端末がありません")
				return
			}
		}
		owner := ""
		for _, lk := range s.locks.status() {
			if lk.Device == device {
				owner = lk.Owner
			}
		}
		if owner != "" && owner != user {
			log.Printf("tcp: %s user=%q cmd: 端末は %q が使用中のため拒否", remote, user, owner)
			cmdErr("他のユーザーが使用中です")
			return
		}
		home, err := s.dialHome()
		if err != nil {
			log.Printf("dial home: %v", err)
			cmdErr("家側ブリッジへ接続できません")
			return
		}
		defer home.Close()
		home.SetDeadline(time.Now().Add(10 * time.Second))
		if _, err := fmt.Fprintf(home, "ROTATE %s\n", device); err != nil {
			cmdErr("家側ブリッジへ送信できません")
			return
		}
		resp, err := bufio.NewReader(io.LimitReader(home, 4096)).ReadString('\n')
		if err != nil && resp == "" {
			log.Printf("tcp: %s user=%q cmd: ブリッジ応答なし", remote, user)
			cmdErr("ブリッジから応答がありません")
			return
		}
		client.SetWriteDeadline(time.Now().Add(5 * time.Second))
		io.WriteString(client, resp)
		log.Printf("tcp: %s user=%q device=%q cmd=ROTATE -> %q", remote, user, device, strings.TrimSpace(resp))
		return
	}
	if role == "adb" {
		// adb 転送: 操作可の許可があり、端末が自分 (か管理者) の使用中か
		// 空いているときだけ。ロックは取らない。
		if perm != "operator" {
			log.Printf("tcp: %s user=%q adb には操作可の許可が必要です", remote, user)
			return
		}
		owner := ""
		for _, lk := range s.locks.status() {
			if lk.Device == device {
				owner = lk.Owner
			}
		}
		if owner != "" && owner != user && !isAdmin(user) {
			log.Printf("tcp: %s user=%q adb: 端末は %q が使用中", remote, user, owner)
			return
		}
		home, err := s.dialHome()
		if err != nil {
			log.Printf("dial home: %v", err)
			return
		}
		defer home.Close()
		if _, err := io.WriteString(home, "ADB\n"); err != nil {
			return
		}
		if n := reader.Buffered(); n > 0 {
			buf, _ := reader.Peek(n)
			home.Write(buf)
		}
		log.Printf("tcp: %s user=%q device=%q role=\"adb\" 接続", remote, user, device)
		pipe(client, home)
		log.Printf("tcp: %s user=%q adb 切断", remote, user)
		return
	}
	connID, holder, ok := s.locks.acquire(user, device, force)
	if !ok {
		log.Printf("tcp: %s user=%q device=%q 使用中 (保持者=%q) のため拒否", remote, user, device, holder)
		sessErr(fmt.Sprintf("使用中です (%s さんが利用中)", holder))
		return
	}
	defer s.locks.release(device, connID)
	log.Printf("tcp: %s user=%q device=%q role=%q 接続", remote, user, device, role)

	home, err := s.dialHome()
	if err != nil {
		log.Printf("dial home: %v", err)
		return
	}
	defer home.Close()
	s.locks.setCloser(device, connID, func() { client.Close(); home.Close() })
	// ブリッジへ接続先の端末と役割、画質、音声有無を伝える (ブリッジ側プロトコル)
	audioFlag := "0"
	if audio {
		audioFlag = "1"
	}
	if _, err := fmt.Fprintf(home, "DEVICE %s %s %s %s %s\n", device, role, br, ms, audioFlag); err != nil {
		return
	}
	if n := reader.Buffered(); n > 0 {
		buf, _ := reader.Peek(n)
		home.Write(buf)
	}
	pipe(client, home)
	log.Printf("tcp: %s user=%q 切断", remote, user)
}

// WebSocket データ接続: 最初のテキストメッセージでトークンを検証
func (s *server) handleWS(w http.ResponseWriter, r *http.Request) {
	ws, err := wsAccept(w, r)
	if err != nil {
		return
	}
	defer ws.close()
	remote := r.RemoteAddr

	ws.conn.SetReadDeadline(time.Now().Add(5 * time.Second))
	_, msg, err := ws.readMessage()
	if err != nil {
		return
	}
	// 最初のメッセージ: JSON {"token","device","role","br","ms","force","audio"} か、旧形式のトークンそのもの
	token := strings.TrimSpace(string(msg))
	device := "-"
	role := ""
	br, ms := "-", "-"
	force := false
	audio := false
	var hello struct {
		Token  string `json:"token"`
		Device string `json:"device"`
		Role   string `json:"role"`
		Br     int    `json:"br"`
		Ms     int    `json:"ms"`
		Force  bool   `json:"force"`
		Audio  bool   `json:"audio"`
	}
	if json.Unmarshal(msg, &hello) == nil && hello.Token != "" {
		token = hello.Token
		if hello.Device != "" {
			device = hello.Device
		}
		if hello.Role == "video" || hello.Role == "control" || hello.Role == "audio" {
			role = hello.Role
		}
		if hello.Br > 0 {
			br = fmt.Sprint(hello.Br)
		}
		if hello.Ms > 0 {
			ms = fmt.Sprint(hello.Ms)
		}
		force = hello.Force
		audio = hello.Audio
	}
	user, ok := s.sessions.validate(token)
	if !ok {
		log.Printf("ws: %s セッション無効", remote)
		return
	}
	ws.conn.SetReadDeadline(time.Time{})
	if role == "" {
		role = s.nextRole(device)
	}
	if device == "-" && !isAdmin(user) {
		device = s.firstPermittedDevice(user)
		if device == "" {
			msg, _ := json.Marshal(map[string]string{"error": "forbidden"})
			ws.writeFrame(0x1, msg)
			log.Printf("ws: %s user=%q アクセスできる端末がありません", remote, user)
			return
		}
	}
	perm := "operator"
	if device != "-" {
		perm = s.devicePerm(user, device)
	}
	if perm == "none" {
		msg, _ := json.Marshal(map[string]string{"error": "forbidden"})
		ws.writeFrame(0x1, msg)
		log.Printf("ws: %s user=%q device=%q へのアクセス権がありません", remote, user, device)
		return
	}
	if role == "control" && perm == "viewer" {
		msg, _ := json.Marshal(map[string]string{"error": "viewer", "owner": user})
		ws.writeFrame(0x1, msg)
		log.Printf("ws: %s user=%q は閲覧のみのため操作接続を拒否", remote, user)
		return
	}
	connID, holder, ok := s.locks.acquire(user, device, force)
	if !ok {
		// 使用中であることをクライアントへ伝えてから切る
		msg, _ := json.Marshal(map[string]string{"error": "in_use", "owner": holder})
		ws.writeFrame(0x1, msg)
		log.Printf("ws: %s user=%q device=%q 使用中 (保持者=%q) のため拒否", remote, user, device, holder)
		return
	}
	defer s.locks.release(device, connID)
	log.Printf("ws: %s user=%q device=%q role=%q 接続", remote, user, device, role)

	home, err := s.dialHome()
	if err != nil {
		log.Printf("dial home: %v", err)
		return
	}
	defer home.Close()
	s.locks.setCloser(device, connID, func() { ws.close(); home.Close() })
	audioFlag := "0"
	if audio {
		audioFlag = "1"
	}
	if _, err := fmt.Fprintf(home, "DEVICE %s %s %s %s %s\n", device, role, br, ms, audioFlag); err != nil {
		return
	}

	done := make(chan struct{}, 2)
	go func() { // ブラウザ -> 家
		for {
			_, data, err := ws.readMessage()
			if err != nil {
				break
			}
			if _, err := home.Write(data); err != nil {
				break
			}
		}
		done <- struct{}{}
	}()
	go func() { // 家 -> ブラウザ
		buf := make([]byte, 65536)
		for {
			n, err := home.Read(buf)
			if n > 0 {
				if werr := ws.writeBinary(buf[:n]); werr != nil {
					break
				}
			}
			if err != nil {
				break
			}
		}
		done <- struct{}{}
	}()
	<-done
	log.Printf("ws: %s user=%q 切断", remote, user)
}

// ブリッジから端末一覧 JSON を取る (3秒キャッシュ)
func (s *server) devicesJSON() ([]byte, error) {
	s.devMu.Lock()
	defer s.devMu.Unlock()
	if s.devCache != nil && time.Since(s.devAt) < 3*time.Second {
		return s.devCache, nil
	}
	home, err := s.dialHome()
	if err != nil {
		return nil, err
	}
	defer home.Close()
	home.SetDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.WriteString(home, "LIST\n"); err != nil {
		return nil, err
	}
	line, err := bufio.NewReader(io.LimitReader(home, 65536)).ReadBytes('\n')
	if err != nil && len(line) == 0 {
		return nil, err
	}
	s.devCache = line
	s.devAt = time.Now()
	return line, nil
}

type deviceInfo struct {
	Serial string `json:"serial"`
	Model  string `json:"model"`
	State  string `json:"state"`
}

func (s *server) listDevices() []deviceInfo {
	raw, err := s.devicesJSON()
	if err != nil {
		return nil
	}
	var out []deviceInfo
	if err := json.Unmarshal(raw, &out); err != nil {
		return nil
	}
	return out
}

// そのユーザーがアクセスできる最初の利用可能端末 (無ければ "")
func (s *server) firstPermittedDevice(user string) string {
	for _, d := range s.listDevices() {
		if d.State == "device" && s.devicePerm(user, d.Serial) != "none" {
			return d.Serial
		}
	}
	return ""
}

// 端末一覧: Authorization: Bearer <token> で認証し、
// ブリッジの LIST 応答 (JSON) をそのまま返す。3秒キャッシュ。
func (s *server) handleDevices(w http.ResponseWriter, r *http.Request) {
	tok := strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer ")
	if _, ok := s.sessions.validate(tok); !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	line, err := s.devicesJSON()
	if err != nil {
		http.Error(w, "home unreachable", http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.Write(line)
}

// GET /preview?device=<serial> -> 端末画面のプレビュー PNG。
// プレビューの表示ルール: 利用中でない端末は全員、利用中の端末は
// 現在の利用者本人と管理者だけ (他の第三者には渡さない)。
func (s *server) handlePreview(w http.ResponseWriter, r *http.Request) {
	user, ok := s.bearerUser(r)
	if !ok {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	serial := r.URL.Query().Get("device")
	if serial == "" {
		http.Error(w, "device required", http.StatusBadRequest)
		return
	}
	// 利用中チェック (ロック保持者がいるか)
	owner := ""
	for _, lk := range s.locks.status() {
		if lk.Device == serial {
			owner = lk.Owner
		}
	}
	if owner != "" && owner != user && !isAdmin(user) {
		http.Error(w, "preview forbidden while in use", http.StatusForbidden)
		return
	}
	// 2秒キャッシュ (一覧画面のポーリングでブリッジを叩きすぎない)
	s.prevMu.Lock()
	if ent, ok := s.prevCache[serial]; ok && time.Since(ent.at) < 2*time.Second {
		png := ent.png
		s.prevMu.Unlock()
		w.Header().Set("Content-Type", "image/png")
		w.Write(png)
		return
	}
	s.prevMu.Unlock()

	home, err := s.dialHome()
	if err != nil {
		http.Error(w, "home unreachable", http.StatusBadGateway)
		return
	}
	defer home.Close()
	home.SetDeadline(time.Now().Add(10 * time.Second))
	if _, err := fmt.Fprintf(home, "SNAP %s\n", serial); err != nil {
		http.Error(w, "home write failed", http.StatusBadGateway)
		return
	}
	br := bufio.NewReader(io.LimitReader(home, 32<<20))
	head, err := br.ReadString('\n')
	if err != nil {
		http.Error(w, "home read failed", http.StatusBadGateway)
		return
	}
	var n int
	if _, err := fmt.Sscanf(head, "OK %d", &n); err != nil || n <= 0 || n > 32<<20 {
		http.Error(w, "snapshot failed", http.StatusBadGateway)
		return
	}
	png := make([]byte, n)
	if _, err := io.ReadFull(br, png); err != nil {
		http.Error(w, "home read failed", http.StatusBadGateway)
		return
	}
	s.prevMu.Lock()
	if s.prevCache == nil {
		s.prevCache = map[string]prevEntry{}
	}
	s.prevCache[serial] = prevEntry{png: png, at: time.Now()}
	s.prevMu.Unlock()
	w.Header().Set("Content-Type", "image/png")
	w.Write(png)
}

func isPositiveInt(s string) bool {
	if s == "" {
		return false
	}
	for _, ch := range s {
		if ch < '0' || ch > '9' {
			return false
		}
	}
	return true
}

func pipe(a, b net.Conn) {
	done := make(chan struct{}, 2)
	cp := func(dst, src net.Conn) {
		io.Copy(dst, src)
		if tc, ok := dst.(*net.TCPConn); ok {
			tc.CloseWrite()
		}
		done <- struct{}{}
	}
	go cp(a, b)
	go cp(b, a)
	<-done
}

// ---------- 管理コマンド ----------

func readPassword() string {
	if p := os.Getenv("RELAY_PASSWORD"); p != "" {
		return p
	}
	fmt.Fprint(os.Stderr, "Password (入力が見えます。履歴に残したくない場合は RELAY_PASSWORD 環境変数で): ")
	line, _ := bufio.NewReader(os.Stdin).ReadString('\n')
	return strings.TrimRight(line, "\r\n")
}

// corsMiddleware は公開 Web クライアント (GitHub Pages 等の別オリジン) から
// API を呼べるようにするための CORS 対応。
// 認証は Cookie ではなく Bearer トークン (ログインで発行し、クライアントが
// ヘッダで提示) なので、Origin をそのまま許可しても Cookie 混同の危険はない。
// ブラウザの preflight (OPTIONS) にはボディなしで即答する。
// WebSocket (/ws) はブラウザ仕様上 CORS の対象外で、接続後の先頭メッセージで
// トークンを検証するため、ここでは何もしない (ヘッダだけ付けて素通し)。
func corsMiddleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		origin := r.Header.Get("Origin")
		if origin != "" {
			w.Header().Set("Access-Control-Allow-Origin", origin)
			w.Header().Set("Vary", "Origin")
			w.Header().Set("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
			w.Header().Set("Access-Control-Allow-Headers", "Authorization, Content-Type")
			w.Header().Set("Access-Control-Max-Age", "86400")
		}
		if r.Method == http.MethodOptions {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		next.ServeHTTP(w, r)
	})
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: relay serve|adduser <name>|deluser <name>|listusers")
	os.Exit(2)
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	usersPath := os.Getenv("RELAY_USERS")
	if usersPath == "" {
		usersPath = "/etc/relay/users.json"
	}

	switch os.Args[1] {
	case "adduser", "deluser", "listusers":
		store, err := loadUsers(usersPath)
		if err != nil {
			log.Fatalf("users 読み込み失敗: %v", err)
		}
		switch os.Args[1] {
		case "adduser":
			if len(os.Args) < 3 {
				usage()
			}
			pw := readPassword()
			if len(pw) < 8 {
				log.Fatalf("パスワードは8文字以上にしてください")
			}
			if err := store.setUser(os.Args[2], pw); err != nil {
				log.Fatal(err)
			}
			fmt.Printf("user %q を登録しました\n", os.Args[2])
		case "deluser":
			if len(os.Args) < 3 {
				usage()
			}
			if err := store.deleteUser(os.Args[2]); err != nil {
				log.Fatal(err)
			}
			fmt.Printf("user %q を削除しました\n", os.Args[2])
		case "listusers":
			for _, n := range store.names() {
				fmt.Println(n)
			}
		}

	case "serve":
		fs := flag.NewFlagSet("serve", flag.ExitOnError)
		listen := fs.String("listen", ":8443", "TCPデータ接続の待受")
		httpsAddr := fs.String("https", ":8444", "ログイン/Web配信用の待受")
		target := fs.String("target", "10.10.0.2:5555", "家側ブリッジ (WireGuard内。既定値は例示アドレス、実環境では -target で指定)")
		webDir := fs.String("web", "/usr/local/share/android-remote/web", "Webクライアントの置き場所")
		cert := fs.String("cert", "", "TLS証明書 (空なら平文HTTP: テスト用)")
		key := fs.String("key", "", "TLS秘密鍵")
		fs.Parse(os.Args[2:])

		store, err := loadUsers(usersPath)
		if err != nil {
			log.Fatalf("users 読み込み失敗: %v", err)
		}
		srv := &server{
			users:    store,
			sessions: &sessionStore{m: map[string]session{}},
			locks:    newLockManager(),
			target:   *target,
			failures: map[string][]time.Time{},
		}

		mux := http.NewServeMux()
		mux.HandleFunc("/login", srv.handleLogin)
		mux.HandleFunc("/me", srv.handleMe)
		mux.HandleFunc("/me/password", srv.handleMePassword)
		mux.HandleFunc("/devices", srv.handleDevices)
		mux.HandleFunc("/preview", srv.handlePreview)
		mux.HandleFunc("/session", srv.handleSessionStatus)
		mux.HandleFunc("/admin/users", srv.handleAdminUsers)
		mux.HandleFunc("/admin/users/delete", srv.handleAdminDeleteUser)
		mux.HandleFunc("/admin/kick", srv.handleAdminKick)
		mux.HandleFunc("/admin/transfer", srv.handleAdminTransfer)
		mux.HandleFunc("/ws", srv.handleWS)
		mux.Handle("/", http.FileServer(http.Dir(*webDir)))

		handler := corsMiddleware(mux)
		go func() {
			var err error
			if *cert != "" {
				log.Printf("https: %s (TLS)", *httpsAddr)
				err = http.ListenAndServeTLS(*httpsAddr, *cert, *key, handler)
			} else {
				log.Printf("https: %s (平文! テスト以外では -cert を指定すること)", *httpsAddr)
				err = http.ListenAndServe(*httpsAddr, handler)
			}
			log.Fatalf("https: %v", err)
		}()

		ln, err := net.Listen("tcp", *listen)
		if err != nil {
			log.Fatalf("listen: %v", err)
		}
		log.Printf("relay serve: tcp %s -> %s", *listen, *target)
		for {
			c, err := ln.Accept()
			if err != nil {
				log.Printf("accept: %v", err)
				continue
			}
			go srv.handleTCP(c)
		}

	default:
		usage()
	}
}
