import {spawn} from 'node:child_process'
import {once} from 'node:events'
import {mkdtemp, readFile, rm} from 'node:fs/promises'
import {tmpdir} from 'node:os'
import {join} from 'node:path'
import {setTimeout as delay} from 'node:timers/promises'
import {chromium} from '@playwright/test'

export async function openBrowser() {
  const channel = process.env.NETDISK_BROWSER_CHANNEL || 'msedge'
  // Avoid repeated Windows logon failures with fresh Edge profiles (WebView2Feedback #5722).
  const args = process.platform === 'win32' && channel === 'msedge'
    ? ['--disable-features=AutofillAiWalletPrivatePasses'] : []
  // Let Playwright own the temporary profile for installed browser channels.
  if (process.platform !== 'win32' || channel !== 'msedge' || !process.env.NETDISK_EDGE_PATH) {
    const browser = await chromium.launch({channel, args})
    return {browser, close: () => browser.close()}
  }

  const profile = await mkdtemp(join(tmpdir(), 'netdisk-edge-'))
  const exe = process.env.NETDISK_EDGE_PATH
  const child = spawn(exe, [...args, '--headless=new', '--no-first-run', '--disable-background-networking',
    '--remote-debugging-address=127.0.0.1', '--remote-debugging-port=0',
    '--user-data-dir=' + profile, 'about:blank'], {windowsHide: true, stdio: 'ignore'})
  let failure
  const exited = once(child, 'exit').catch(error => { failure = error })
  let browser
  async function close() {
    if (browser?.isConnected()) {
      const session = await browser.newBrowserCDPSession().catch(() => null)
      await session?.send('Browser.close').catch(() => {})
      await browser.close().catch(() => {})
      await Promise.race([exited, delay(2000)])
    }
    if (child.pid && child.exitCode === null) child.kill()
    await exited
    await rm(profile, {recursive: true, force: true, maxRetries: 5, retryDelay: 200})
  }
  try {
    for (let attempt = 0; attempt < 150; attempt++) {
      if (failure) throw failure
      if (child.exitCode !== null) throw new Error('Edge exited at startup: ' + child.exitCode)
      const portFile = await readFile(join(profile, 'DevToolsActivePort'), 'utf8')
        .catch(error => { if (error.code !== 'ENOENT') throw error })
      const [port, path] = (portFile || '').trim().split(/\r?\n/)
      if (/^\d+$/.test(port) && path?.startsWith('/devtools/browser/')) {
        browser = await chromium.connectOverCDP('ws://127.0.0.1:' + port + path, {timeout: 15000})
        return {browser, close}
      }
      await delay(100)
    }
    throw new Error('Edge did not publish a debugging endpoint')
  } catch (error) {
    await close()
    throw error
  }
}
