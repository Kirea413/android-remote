import fs from 'node:fs'
import path from 'node:path'
import react from '@vitejs/plugin-react'
import tailwindcss from '@tailwindcss/vite'
import { defineConfig, type Plugin } from 'vite'

// ビルドごとに変わるID。JS へ埋め込むのと dist/version.json に書き出すのを
// 同じ値にし、開いている画面が古いビルドのままになっていないかを
// クライアント側で照合できるようにする (サーバー更新の検出用)。
const buildId = `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`

function writeVersionJson(): Plugin {
  return {
    name: 'write-version-json',
    writeBundle(options) {
      const dir = options.dir ?? path.resolve(__dirname, 'dist')
      fs.mkdirSync(dir, { recursive: true })
      fs.writeFileSync(path.join(dir, 'version.json'), JSON.stringify({ buildId }) + '\n')
    },
  }
}

// https://vite.dev/config/
export default defineConfig({
  plugins: [react(), tailwindcss(), writeVersionJson()],
  define: {
    __BUILD_ID__: JSON.stringify(buildId),
    // 公開 Web クライアント (GitHub Pages 等) としてビルドするときは
    // VITE_STANDALONE=1 を付ける。接続先サーバーをログイン画面で指定する
    // 動作になる (relay 同梱配信では false で従来どおり same-origin)。
    __STANDALONE__: JSON.stringify(process.env.VITE_STANDALONE === '1'),
  },
  resolve: {
    alias: {
      '@': path.resolve(__dirname, './src'),
    },
  },
})
