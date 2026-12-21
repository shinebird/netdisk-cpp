import {defineConfig} from 'vite'
import {readFileSync} from 'node:fs'
import vue from '@vitejs/plugin-vue'
export default defineConfig({
  base: '/user/',
  publicDir: false,
  plugins: [vue({template: {transformAssetUrls: {includeAbsolute: false}}}), {
    name:'upload-hash-license',
    generateBundle() {
      this.emitFile({type:'asset',fileName:'desk-assets/noble-hashes.LICENSE.txt',
        source:readFileSync(new URL('./node_modules/@noble/hashes/LICENSE',import.meta.url))})
    }
  }],
  build: {
    assetsDir: 'desk-assets',
    rollupOptions: { input: ['index.html', 'login.html', 'files.html', 'downloadAndExtract.html', 'batchUploadFiles.html','transferTasks.html'] }
  }
})
