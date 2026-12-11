import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

// Run against an isolated netdisk instance with a disposable user.
const [origin, username] = process.argv.slice(2)
const password = process.env.NETDISK_TEST_PASSWORD
if (!origin || !username || !password) throw new Error('Expected origin, username and NETDISK_TEST_PASSWORD')
const {browser, close} = await openBrowser()
try {
  for (const [width, height, touch] of [[390, 844, true], [820, 1180, true], [1366, 912, true], [1440, 900, false]]) {
    const context = await browser.newContext({viewport: {width, height}, hasTouch: touch, ignoreHTTPSErrors: true})
    const page = await context.newPage()
    const errors = []
    page.on('pageerror', error => errors.push(error.message))
    const response = await page.goto(origin + '/user/index')
    const etag = await response.headerValue('etag')
    assert.ok(etag)
    const cached = await context.request.get(origin + '/user/index', {headers: {'If-None-Match': etag}})
    assert.equal(cached.status(), 304)
    await page.getByRole('heading', {name: '我的网盘'}).waitFor()
    assert.equal(await page.locator('main a').count(), 3)
    assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth))
    await page.locator('main img').evaluateAll(images => Promise.all(images.map(i => i.decode())))
    await page.getByRole('link', {name: '登录'}).click()
    const nameInput = page.getByLabel('用户名')
    assert.equal(await nameInput.getAttribute('placeholder'), '请输入您的用户名')
    if (touch) await nameInput.tap()
    else await nameInput.click()
    await page.waitForFunction(() => getComputedStyle(document.querySelector('label[for=username]')).opacity === '1')
    assert.equal(await nameInput.evaluate(el => getComputedStyle(el, '::placeholder').opacity), '0')
    await nameInput.press('Tab')
    await page.waitForFunction(() => document.activeElement.id === 'password' &&
      getComputedStyle(document.querySelector('label[for=password]')).opacity === '1' &&
      getComputedStyle(document.querySelector('label[for=username]')).opacity === '0')
    await page.getByLabel('用户名').fill(username)
    await page.getByLabel('密码').fill(password + 'wrong')
    await page.getByRole('button', {name: '登录'}).click()
    await page.getByRole('alert').waitFor()
    await page.getByLabel('密码').fill(password)
    await Promise.all([
      page.waitForURL('**/user/files', {waitUntil: 'commit'}),
      page.getByLabel('密码').press('Enter')
    ])
    await page.waitForFunction(() => typeof currentPath !== 'undefined' && currentPath === 'root' && Array.isArray(fileInfos))
    const check = await context.newPage()
    await check.goto(origin + '/user/index')
    assert.equal(await check.evaluate(async () => (await fetch('/service/capabilities', {
      headers: {username: localStorage.getItem('username'), Token: localStorage.getItem('Token')}
    })).status), 200)
    if (width === 1440) {
      const listing = '**/service/file/listFiles'
      const initial = await page.evaluate(() => JSON.stringify(fileInfos))
      for (const [status, message] of [[403, '没有权限读取此目录'], [404, '找不到此目录'],
        [500, '读取文件列表失败'], [0, '请检查网络连接'], [401, '请重新登录']]) {
        await page.route(listing, route => status ? route.fulfill({status, body: ''}) : route.abort())
        const dialog = page.waitForEvent('dialog').then(async alert => {
          const text = alert.message()
          await alert.dismiss()
          return text
        })
        const redirected = status === 401 ? page.waitForURL('**/user/login') : undefined
        await page.evaluate(() => { void getFileInfos('unavailable') })
        assert.ok((await dialog).includes(message))
        await redirected
        if (status !== 401) {
          assert.equal(new URL(page.url()).pathname, '/user/files')
          assert.equal(await page.evaluate(() => JSON.stringify(fileInfos)), initial)
        }
        await page.unroute(listing)
      }
    }
    assert.deepEqual(errors, [])
    await context.close()
    console.log('PASS: homepage, links, login rejection and successful login at', width, height)
  }
} finally {
  await close()
}
