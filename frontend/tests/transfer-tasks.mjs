import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,source,destination]=process.argv.slice(2)
const password=process.env.NETDISK_TEST_PASSWORD
const {browser,close}=await openBrowser()
try{
  const context=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:true,viewport:{width:390,height:844}})
  context.setDefaultTimeout(14000)
  const page=await context.newPage()
  const errors=[]
  page.on('pageerror',e=>errors.push(e.name))
  const button=(p,name)=>p.getByRole('button',{name,exact:true})
  async function login(){
    await page.goto(origin+'/user/login')
    await page.getByLabel('用户名').fill('user')
    await page.getByLabel('密码').fill(password)
    await Promise.all([page.waitForURL('**/user/files'),button(page,'登录').click()])
  }
  await login()
  let id,posts=0,legacy=0
  await page.route('**/service/util/downloadAndExtract',route=>{legacy++;return route.abort()})
  await page.route('**/service/transfer/extract',async route=>{
    posts++
    id=route.request().postDataJSON().taskId
    const reply=await route.fetch()
    assert.equal(reply.status(),202)
    await route.abort()
  })
  await page.goto(origin+'/user/downloadAndExtract')
  await page.getByLabel('下载链接').fill(source)
  await page.getByLabel('保存路径').fill(destination)
  await button(page,'开始下载').tap()
  await page.getByText(/服务器已受理/).waitFor()
  assert.match(id,/^[a-f0-9]{32}$/)
  const row=p=>p.getByRole('article',{name:'下载并解压 '+id,exact:true})
  const live=p=>row(p).getByText('实时更新',{exact:true}).waitFor()
  await live(page)
  await page.reload()
  await live(page)
  assert.equal(posts,1)
  assert.equal(legacy,0)
  console.log('PASS lost start reply, status recovery, no legacy fallback, live progress after reload')

  await button(page,'user').press('Enter')
  await Promise.all([page.waitForURL('**/user/login?next=*'),button(page,'退出登录').click()])
  await login()
  await page.goto(origin+'/user/index')
  await page.getByRole('link',{name:/后台任务/}).tap()
  await live(page)
  await page.getByLabel('任务类型').selectOption('BATCH_UPLOAD')
  assert.equal(await row(page).count(),0)
  await page.getByLabel('任务类型').selectOption('DOWNLOAD_AND_EXTRACT')
  await page.getByLabel('任务状态').selectOption('RUNNING')
  await row(page).getByText('任务详情').click()
  await row(page).getByText(id,{exact:true}).waitFor()
  assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  assert.ok(await page.evaluate(s=>!JSON.stringify(localStorage).includes(s),source))
  const tab=await context.newPage()
  await tab.route('**/service/websocket/ticket',route=>route.abort())
  await tab.goto(origin+'/user/transferTasks')
  await row(tab).getByText('定时刷新').waitFor()
  await page.getByLabel('任务状态').selectOption('')
  page.once('dialog',dialog=>dialog.dismiss())
  await button(row(page),'停止传输').tap()
  await live(page)
  page.once('dialog',dialog=>dialog.accept())
  await button(row(page),'停止传输').tap()
  for(const current of [page,tab])await row(current).getByText('已停止',{exact:true}).waitFor()
  assert.deepEqual(errors,[])
  console.log('PASS login recovery, task filters, mobile width, stop confirmation and polling fallback')
}finally{await close()}
