import {defineConfig} from 'vite'
import vue from '@vitejs/plugin-vue'
export default defineConfig({
  base: '/user/',
  publicDir: false,
  plugins: [vue({template: {transformAssetUrls: {includeAbsolute: false}}})],
  build: {
    assetsDir: 'desk-assets',
    rollupOptions: { input: ['index.html', 'login.html', 'files.html', 'downloadAndExtract.html', 'batchUploadFiles.html'] }
  }
})
