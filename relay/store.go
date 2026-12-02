package main

// アカウントストア: ユーザー名 -> PBKDF2-HMAC-SHA256(パスワード)
// ファイルは JSON。生パスワードは保存しない。
//
// 管理コマンド (relay バイナリ):
//   relay adduser <name>     標準入力からパスワードを読んで登録/更新
//   relay deluser <name>
//   relay listusers

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"os"
	"sort"
	"sync"
)

const pbkdf2Iter = 210000

type userRecord struct {
	Salt string `json:"salt"` // hex
	Hash string `json:"hash"` // hex
	Iter int    `json:"iter"`
	Role string `json:"role,omitempty"` // "" / "user" = 操作可, "viewer" = 閲覧のみ (上限)
	// 端末ごとの許可: serial -> "viewer" / "operator"。無い端末はアクセス不可。
	Devices map[string]string `json:"devices,omitempty"`
}

type userStore struct {
	mu    sync.Mutex
	path  string
	Users map[string]userRecord `json:"users"`
}

func pbkdf2SHA256(password, salt []byte, iter, keyLen int) []byte {
	hLen := 32
	numBlocks := (keyLen + hLen - 1) / hLen
	var dk []byte
	for block := 1; block <= numBlocks; block++ {
		mac := hmac.New(sha256.New, password)
		mac.Write(salt)
		mac.Write([]byte{byte(block >> 24), byte(block >> 16), byte(block >> 8), byte(block)})
		u := mac.Sum(nil)
		t := make([]byte, len(u))
		copy(t, u)
		for i := 1; i < iter; i++ {
			mac = hmac.New(sha256.New, password)
			mac.Write(u)
			u = mac.Sum(nil)
			for j := range t {
				t[j] ^= u[j]
			}
		}
		dk = append(dk, t...)
	}
	return dk[:keyLen]
}

func loadUsers(path string) (*userStore, error) {
	s := &userStore{path: path, Users: map[string]userRecord{}}
	b, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return s, nil
	}
	if err != nil {
		return nil, err
	}
	if len(b) > 0 {
		if err := json.Unmarshal(b, s); err != nil {
			return nil, err
		}
	}
	return s, nil
}

func (s *userStore) save() error {
	b, err := json.MarshalIndent(s, "", "  ")
	if err != nil {
		return err
	}
	tmp := s.path + ".tmp"
	if err := os.WriteFile(tmp, b, 0600); err != nil {
		return err
	}
	return os.Rename(tmp, s.path)
}

func (s *userStore) setUser(name, password string) error {
	salt := make([]byte, 16)
	if _, err := rand.Read(salt); err != nil {
		return err
	}
	hash := pbkdf2SHA256([]byte(password), salt, pbkdf2Iter, 32)
	s.mu.Lock()
	defer s.mu.Unlock()
	rec := userRecord{
		Salt: hex.EncodeToString(salt),
		Hash: hex.EncodeToString(hash),
		Iter: pbkdf2Iter,
	}
	if old, ok := s.Users[name]; ok {
		rec.Role = old.Role // パスワード更新では権限を維持する
		rec.Devices = old.Devices
	}
	s.Users[name] = rec
	return s.save()
}

// パスワードだけを変更する (権限は維持)。ユーザーがいなければ false。
func (s *userStore) updatePassword(name, password string) (bool, error) {
	s.mu.Lock()
	_, ok := s.Users[name]
	s.mu.Unlock()
	if !ok {
		return false, nil
	}
	if err := s.setUser(name, password); err != nil {
		return false, err
	}
	return true, nil
}

// 権限を変更する。ユーザーがいなければ false。
func (s *userStore) setRole(name, role string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	rec, ok := s.Users[name]
	if !ok {
		return false, nil
	}
	rec.Role = role
	s.Users[name] = rec
	return true, s.save()
}

func (s *userStore) exists(name string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, ok := s.Users[name]
	return ok
}

// 保存されている権限を返す (未設定は "user")
func (s *userStore) roleOf(name string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if rec, ok := s.Users[name]; ok && rec.Role == "viewer" {
		return "viewer"
	}
	return "user"
}

// 端末ごとの許可を返す: "operator" / "viewer" / "" (アクセス不可)
func (s *userStore) devicePerm(name, serial string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if rec, ok := s.Users[name]; ok && rec.Devices != nil {
		if p := rec.Devices[serial]; p == "operator" || p == "viewer" {
			return p
		}
	}
	return ""
}

// 端末ごとの許可を設定する。perm が "" なら許可を取り消す。
func (s *userStore) setDevicePerm(name, serial, perm string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	rec, ok := s.Users[name]
	if !ok {
		return false, nil
	}
	if rec.Devices == nil {
		rec.Devices = map[string]string{}
	}
	if perm == "" {
		delete(rec.Devices, serial)
	} else {
		rec.Devices[serial] = perm
	}
	s.Users[name] = rec
	return true, s.save()
}

// 端末ごとの許可の一覧 (コピー) を返す
func (s *userStore) devicePerms(name string) map[string]string {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := map[string]string{}
	if rec, ok := s.Users[name]; ok {
		for k, v := range rec.Devices {
			out[k] = v
		}
	}
	return out
}

func (s *userStore) deleteUser(name string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.Users, name)
	return s.save()
}

func (s *userStore) verify(name, password string) bool {
	s.mu.Lock()
	rec, ok := s.Users[name]
	s.mu.Unlock()
	if !ok {
		// タイミング差を減らすためダミー計算
		pbkdf2SHA256([]byte(password), make([]byte, 16), pbkdf2Iter, 32)
		return false
	}
	salt, err1 := hex.DecodeString(rec.Salt)
	want, err2 := hex.DecodeString(rec.Hash)
	if err1 != nil || err2 != nil {
		return false
	}
	got := pbkdf2SHA256([]byte(password), salt, rec.Iter, len(want))
	return subtle.ConstantTimeCompare(got, want) == 1
}

func (s *userStore) names() []string {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]string, 0, len(s.Users))
	for n := range s.Users {
		out = append(out, n)
	}
	sort.Strings(out)
	return out
}
