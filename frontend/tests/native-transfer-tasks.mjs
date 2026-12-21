import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,id,destination]=process.argv.slice(2)
const {browser,close}=await openBrowser()
try{
  const page=await browser.newPage({ignoreHTTPSErrors:true})
  page.setDefaultTimeout(15000)
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录'}).click()])
  await page.goto(origin+'/user/transferTasks')
  const row=page.getByRole('article',{name:'下载并解压 '+id,exact:true})
  await row.getByText('实时更新',{exact:true}).waitFor()
  page.once('dialog',d=>d.accept())
  await row.getByRole('button',{name:'停止传输'}).click()
  await row.getByText('已停止',{exact:true}).waitFor()

  await page.goto(origin+'/user/downloadAndExtract')
  await page.getByLabel('下载链接').fill(process.env.NETDISK_TEST_URL)
  await page.getByLabel('保存路径').fill(destination)
  const accepted=page.waitForResponse(r=>r.url()===origin+'/service/transfer/extract'&&r.status()===202)
  await page.getByRole('button',{name:'开始下载'}).click()
  const snapshot=await (await accepted).json()
  assert.match(snapshot.taskId,/^[a-f0-9]{32}$/)
  console.log(snapshot.taskId)
}finally{await close()}
