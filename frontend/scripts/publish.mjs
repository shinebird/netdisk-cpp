import {copyFile, mkdir, readFile, readdir, rename, rm} from 'node:fs/promises'
import {fileURLToPath} from 'node:url'
import {join} from 'node:path'

const dist = fileURLToPath(new URL('../dist/', import.meta.url))
const target = fileURLToPath(new URL('../../data/user/', import.meta.url))
const assets = 'desk-assets'
const pages = ['index.html', 'login.html', 'files.html', 'downloadAndExtract.html', 'batchUploadFiles.html','transferTasks.html']
const names = await readdir(join(dist, assets))
const entries = await Promise.all(pages.map(name => readFile(join(dist, name), 'utf8')))
for (const html of entries) {
  const refs = [...html.matchAll(/(?:src|href)="\/user\/desk-assets\/([^"]+)"/g)]
  if (!refs.length || refs.some(match => !names.includes(match[1])))
    throw new Error('入口 HTML 缺少有效的构建资源')
}

// Install assets before replacing entry pages. Only this build owns desk-assets/.
await mkdir(join(target, assets), {recursive: true})
for (const name of names) await copyFile(join(dist, assets, name), join(target, assets, name))
for (const name of pages) {
  const temporary = join(target, name + '.new')
  await copyFile(join(dist, name), temporary)
  await rename(temporary, join(target, name))
}
for (const name of await readdir(join(target, assets))) {
  if (!names.includes(name)) await rm(join(target, assets, name))
}
