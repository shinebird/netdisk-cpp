import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,first,second]=process.argv.slice(2)
const {browser,close}=await openBrowser()
const errors=[],commands=[]
async function open(mobile){
  const ctx=await browser.newContext({ignoreHTTPSErrors:true,hasTouch:mobile,
    viewport:mobile?{width:390,height:844}:{width:1260,height:880}})
  ctx.setDefaultTimeout(10000)
  const page=await ctx.newPage()
  page.on('pageerror',e=>errors.push(e.message))
  page.on('request',r=>{
    if(r.url().endsWith('/service/transfer/manage'))commands.push(r.postDataJSON())
  })
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录',exact:true}).click()])
  await page.goto(origin+'/user/transferTasks')
  await page.getByText('实时同步中',{exact:true}).waitFor()
  return page
}
const pick=(page,id)=>page.getByRole('checkbox',{name:'选择任务 '+id,exact:true})
const button=(page,name)=>page.getByRole('button',{name,exact:true})
try{
  const desktop=await open(false),mobile=await open(true)
  await pick(desktop,first).press('Space')
  await pick(desktop,second).check()
  await button(desktop,'取消选择').click()
  assert.equal(await pick(desktop,first).isChecked(),false)
  await desktop.getByLabel('任务状态').selectOption('FAILED')
  await desktop.getByLabel('全选当前结果').check()
  const dialogs=[]
  desktop.once('dialog',d=>{dialogs.push(d.message());return d.accept()})
  await button(desktop,'隐藏所选').click()
  await pick(mobile,second).waitFor({state:'hidden'})
  assert.ok(dialogs[0].includes('已写入'))
  assert.deepEqual(commands[0].tasks.map(t=>t.taskId),[second])
  assert.ok(await pick(mobile,first).isVisible())
  await desktop.getByLabel('任务状态').selectOption('')
  await desktop.getByLabel('记录范围').selectOption('all')
  await pick(desktop,second).waitFor()
  await pick(mobile,first).tap()
  mobile.once('dialog',d=>d.accept())
  await button(mobile,'隐藏所选').tap()
  await pick(mobile,first).waitFor({state:'hidden'})
  await mobile.reload()
  await mobile.getByText('实时同步中',{exact:true}).waitFor()
  await mobile.getByLabel('记录范围').selectOption('hidden')
  await pick(mobile,first).waitFor()
  await pick(mobile,second).waitFor()
  assert.ok(await mobile.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  await mobile.getByLabel('全选当前结果').tap()
  mobile.once('dialog',d=>d.accept())
  await button(mobile,'恢复所选').tap()
  await pick(mobile,first).waitFor({state:'hidden'})
  await pick(mobile,second).waitFor({state:'hidden'})
  await desktop.getByLabel('记录范围').selectOption('visible')
  await pick(desktop,second).waitFor()
  await pick(desktop,first).waitFor()
  assert.equal(commands.length,3)
  assert.equal(commands[2].tasks.length,2)
  assert.ok(commands.every(c=>c.tasks.every(t=>/^[0-9a-f]{32}$/.test(t.instanceId))))

  await desktop.route('**/service/capabilities',async route=>{
    const response=await route.fetch()
    const json=await response.json()
    delete json.taskManagement
    await route.fulfill({response,json})
  })
  await desktop.reload()
  await desktop.getByText('实时同步中',{exact:true}).waitFor()
  assert.equal(await desktop.getByLabel('记录范围').count(),0)
  assert.equal(await desktop.getByLabel('全选当前结果').count(),0)
  assert.deepEqual(errors,[])
  console.log('PASS keyboard, selection, filters, two sessions, mobile, reload and old capabilities')
}finally{await close()}
