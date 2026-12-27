from pathlib import Path
import csv,sys
import matplotlib.pyplot as plt
from matplotlib import font_manager
font=next((n for n in ['Microsoft YaHei','Noto Sans CJK SC','Droid Sans Fallback'] if n in {i.name for i in font_manager.fontManager.ttflist}),'DejaVu Sans')
plt.rcParams.update({'font.family':['DejaVu Sans',font],'font.size':10,'axes.spines.top':False,'axes.spines.right':False,'axes.spines.left':False,'axes.edgecolor':'#becad5','text.color':'#153752','ytick.color':'#53677b','xtick.color':'#53677b'})
rows=list(csv.DictReader(open(sys.argv[1])))
def pick(k,vm,field='roce_rx',s='42',stage=1):
 return float(next(i for i in rows if i['case']==k and i['seed']==s and i['vm']==vm and i['policy']=='shared' and i['stage']==str(stage))[field])
f,axs=plt.subplots(2,2,figsize=(13,8.5))
f.subplots_adjust(left=.075,right=.956,top=.82,bottom=.13,wspace=.24,hspace=.58)
blue='#087F88';orange='#C04D28';indigo='#365995'
f.text(.055,.925,'Jakiro   /   统一参数复测',weight='bold',size=22)
f.text(.055,.874,'纵轴为 vNIC 速率（Gbps）。图 A–C 采用种子 42。图 D 最后一组列出三个种子下的结果。',size=11,color='#54697d')
for ax in axs.flat:
 ax.grid(axis='y',alpha=.2);ax.set_axisbelow(True);ax.tick_params(length=0,pad=5)
for m,a in zip([2,3],axs[0]):
 ns=list(range(50,251 if m==2 else 301,50))
 a.set_title(('A    Fig. 13(a)     两个发送端' if m==2 else 'B    Fig. 13(b)     三个发送端'),loc='left',weight='bold',pad=12)
 a.set_xticks(ns);a.set_xlabel('每个发送端的 QP 数量')
 a.set_ylim(30,184);a.set_yticks([40,80,120,160])
 a.axhline(160,ls='--',color='#6b8395',lw=1)
 a.axhline(160/m,ls='--',color='#6b8395',lw=1)
 vals=[pick(f'{m}x{n}','R1') for n in ns]
 a.plot(ns,vals,color=blue,marker='o',lw=2)
 for x,y in zip(ns,vals):a.text(x,y+7,f'{y:.1f}',ha='center',fontsize=9)
 for i in range(m):
  a.plot(ns,[pick(f'{m}x{n}',f'S{i+1}','roce_tx') for n in ns],lw=1.3,marker=['s','x','+'][i],color=[indigo,orange,'#745DAC'][i])
 a.text(ns[0],129,'接收端合计',color=blue);a.text(ns[0],160/m+10,'各发送端 TX',color=indigo)
c,d=axs[1]
c.set_title('C    Fig. 4(c)     10 QP 与 TCP 竞争',loc='left',weight='bold',pad=12)
for i,(k,name,color) in enumerate([('dhtb','DHTB / RoCE',blue),('stb','STB / RoCE',orange)]):
 x=[j+(-.18 if not i else .18) for j in range(3)]
 vals=[pick(k,'VM3',stage=j+1) for j in range(3)]
 c.bar(x,vals,width=.32,color=color,label=name)
 for z,y in zip(x,vals):c.text(z,y+2,f'{y:.1f}',ha='center')
c.set_xticks([0,1,2],['初始限速','10 TCP','100 TCP']);c.set_ylim(0,109);c.legend(loc='upper right',frameon=False,ncol=2,fontsize=9)
c.set_xlabel('论文第二阶段 STB 的 RoCE 约为 21 Gbps')
d.set_title('D    不超卖时，2 QP 租户仍低于 50G',loc='left',weight='bold',pad=12)
vals=[pick(k,'R2',s=s) for k,s in [('4x2-alone','42'),('4x64-wide','42'),('4x64','42'),('4x64','1'),('4x64','7')]]
d.bar(range(5),vals,width=.6,color=[indigo,indigo,orange,orange,orange])
for i,t in enumerate(vals):d.text(i,t+1,f'{t:.1f}',ha='center')
d.axhline(50,color='#6b8395',ls='--',lw=1);d.set_ylim(0,55);d.set_xticks(range(5),['独跑','400G 下行','种子 42','种子 1','种子 7'])
d.set_xlabel('后三列均为 200G 下行，三个邻居各开 64 QP')
f.text(.055,.045,'A、B 使用独立阶段的稳态均值，虚线为 160G 及其均分值。C 为各阶段后段均值。D 中 400G 与 200G 使用相同的四租户负载。',color='#53677b')
f.savefig(sys.argv[2],dpi=165)
