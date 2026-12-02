package main

// 最小限の WebSocket サーバー実装 (標準ライブラリのみ)。
// バイナリ/テキストの単発フレームと ping/pong、close だけを扱う。
// ブラウザ側クライアントがフラグメント送信しない前提。

import (
	"bufio"
	"crypto/sha1"
	"encoding/base64"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"net/http"
	"strings"
	"sync"
)

const wsGUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

type wsConn struct {
	conn   net.Conn
	reader *bufio.Reader
	wmu    sync.Mutex
}

func wsAccept(w http.ResponseWriter, r *http.Request) (*wsConn, error) {
	if !strings.EqualFold(r.Header.Get("Upgrade"), "websocket") {
		http.Error(w, "not websocket", http.StatusBadRequest)
		return nil, errors.New("not websocket")
	}
	key := r.Header.Get("Sec-WebSocket-Key")
	if key == "" {
		http.Error(w, "missing key", http.StatusBadRequest)
		return nil, errors.New("missing key")
	}
	h := sha1.New()
	h.Write([]byte(key + wsGUID))
	accept := base64.StdEncoding.EncodeToString(h.Sum(nil))

	hj, ok := w.(http.Hijacker)
	if !ok {
		return nil, errors.New("hijack unsupported")
	}
	nc, brw, err := hj.Hijack()
	if err != nil {
		return nil, err
	}
	_, err = brw.WriteString("HTTP/1.1 101 Switching Protocols\r\n" +
		"Upgrade: websocket\r\n" +
		"Connection: Upgrade\r\n" +
		"Sec-WebSocket-Accept: " + accept + "\r\n\r\n")
	if err != nil {
		nc.Close()
		return nil, err
	}
	if err := brw.Flush(); err != nil {
		nc.Close()
		return nil, err
	}
	return &wsConn{conn: nc, reader: brw.Reader}, nil
}

// readMessage は1メッセージ分 (必要ならフラグメントを連結) を返す。
func (c *wsConn) readMessage() (byte, []byte, error) {
	var payload []byte
	var opcode byte
	for {
		hdr := make([]byte, 2)
		if _, err := io.ReadFull(c.reader, hdr); err != nil {
			return 0, nil, err
		}
		fin := hdr[0]&0x80 != 0
		op := hdr[0] & 0x0F
		masked := hdr[1]&0x80 != 0
		length := uint64(hdr[1] & 0x7F)
		switch length {
		case 126:
			b := make([]byte, 2)
			if _, err := io.ReadFull(c.reader, b); err != nil {
				return 0, nil, err
			}
			length = uint64(binary.BigEndian.Uint16(b))
		case 127:
			b := make([]byte, 8)
			if _, err := io.ReadFull(c.reader, b); err != nil {
				return 0, nil, err
			}
			length = binary.BigEndian.Uint64(b)
		}
		if length > 64<<20 {
			return 0, nil, errors.New("frame too large")
		}
		var maskKey [4]byte
		if masked {
			if _, err := io.ReadFull(c.reader, maskKey[:]); err != nil {
				return 0, nil, err
			}
		}
		data := make([]byte, length)
		if _, err := io.ReadFull(c.reader, data); err != nil {
			return 0, nil, err
		}
		if masked {
			for i := range data {
				data[i] ^= maskKey[i%4]
			}
		}
		switch op {
		case 0x9: // ping -> pong
			c.writeFrame(0xA, data)
			continue
		case 0x8: // close
			c.writeFrame(0x8, nil)
			return 0, nil, io.EOF
		case 0xA: // pong
			continue
		}
		if opcode == 0 {
			opcode = op
		}
		payload = append(payload, data...)
		if fin {
			return opcode, payload, nil
		}
	}
}

func (c *wsConn) writeFrame(opcode byte, payload []byte) error {
	c.wmu.Lock()
	defer c.wmu.Unlock()
	var hdr []byte
	hdr = append(hdr, 0x80|opcode)
	switch n := len(payload); {
	case n < 126:
		hdr = append(hdr, byte(n))
	case n <= 0xFFFF:
		hdr = append(hdr, 126, byte(n>>8), byte(n))
	default:
		hdr = append(hdr, 127)
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], uint64(n))
		hdr = append(hdr, b[:]...)
	}
	if _, err := c.conn.Write(hdr); err != nil {
		return err
	}
	_, err := c.conn.Write(payload)
	return err
}

func (c *wsConn) writeBinary(payload []byte) error { return c.writeFrame(0x2, payload) }
func (c *wsConn) close()                          { c.conn.Close() }
