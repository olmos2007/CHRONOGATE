"""Standalone local review report, regenerated from the recorded results."""
from pathlib import Path
import json


def render():
    root = Path(__file__).resolve().parents[1]
    def read(name):
        return json.loads((root / "results" / (name + ".json")).read_text(encoding="utf-8"))
    base = read("baseline_summary")["twins"]["gated"]
    improved = read("twin_summary")["twins"]["gated"]
    names = {"healthy": "Исправный двигатель", "speed": "Смещение N1 на −0,8 п. п.",
             "preexisting": "Отклонение с первого отсчёта", "fuel": "Смещение расхода",
             "heat": "Смещение температуры", "loss": "Потеря эффективности 4%",
             "recovery": "Деградация с восстановлением"}
    rows = []
    for key, r in read("noise_summary").items():
        rows.append(f"<tr><td>{names[key]}</td><td>{r['trials']}</td><td>{r['warnings']}</td>"
                    f"<td>{r['paired']}</td></tr>")
    data = {}
    for key in ("healthy", "loss"):
        obj = read(key)
        data[key] = [[r["t"], r.get("estimated_loss_pct"), r.get("loss_band_pct"),
                      r.get("diagnosis", r["phase"])] for r in obj["series"]]
    text = """<!doctype html><html lang="ru"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>CHRONOGATE · Двойник</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#f3f6fa;color:#11283b;font:16px/1.55 system-ui}
main{max-width:990px;margin:auto;padding:32px 16px 70px}section{background:white;border:1px solid #d9e3ea;border-radius:16px;padding:clamp(14px,3vw,28px);margin:18px 0}
h1{font-size:clamp(30px,5vw,50px);letter-spacing:-.04em;line-height:1.1;margin:12px 0}h2{font-size:22px;line-height:1.25;margin:0 0 12px}p{max-width:74ch}
small,b{color:#096d67}small{font-weight:700;letter-spacing:.08em}header{padding:12px 5px}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:16px}.grid section{margin:0}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}td,th{padding:10px;text-align:right;border-bottom:1px solid #e0e8ee}td:first-child,th:first-child{text-align:left}
.scroll{overflow:auto}button{padding:9px 12px;margin:3px;border:1px solid #acbfc9;border-radius:8px;background:#fff;font:inherit;cursor:pointer}
[aria-pressed=true]{background:#105c60;color:white}canvas{display:block;width:100%;height:240px}
input{width:100%;accent-color:#08756e}output{display:block;min-height:3em;font-weight:600}a{color:#075b79}
@media(max-width:650px){.grid{grid-template-columns:1fr}td,th{padding:6px;font-size:14px}}
</style><main><header><small>CHRONOGATE &nbsp; / &nbsp; ЛОКАЛЬНАЯ ПРОВЕРКА</small>
<h1>Цифровой двойник двигателя</h1>
<p>Два случая, когда предыдущая версия ошибалась. Значения датчиков синтетические. Временные окна для отдельного повтора взяты из архива QNX.</p></header>
<div class="grid"><section><h2>Ошибка датчика N1</h2>При реальных 85% датчик показывает 84,2%. Прежняя версия сообщала о потере эффективности 2,13%.<p><b>Теперь есть подозрение на ошибку N1.</b> Оценка потери скрыта.</p></section>
<section><h2>Смещённая калибровка</h2>Расход выше на 1,5%, температура выше на 4,5 °C с начала записи. Прежняя версия принимала это за норму.<p><b>Теперь калибровка отклонена.</b> Состояние двигателя неизвестно.</p></section></div>
<section><h2>Как меняется оценка потери эффективности</h2>
<button id="loss">С потерей 4%</button><button id="healthy">Исправный</button>
<canvas aria-label="Оценка потери эффективности и заданная потеря во времени"></canvas>
<input type="range" min="0" max="799" value="650" aria-label="Момент наблюдения"><output></output>
Пунктир показывает заданную потерю. Зелёная линия показывает оценку после подтверждения. Светлая полоса отражает разброс каналов. Пробел означает отсутствие оценки.</section>
<section><h2>Повтор по архиву QNX</h2>
<p>На 1 040 пригодных окнах первая тревога появилась через <b>@delay с</b> после начала сбоя. Подтверждение сдвинулось с @old до @new с из-за проверки шести последовательных окон. Ещё 160 окон исключены из диагностики.</p>
<a href="results/twin_summary.json">Сводка повтора</a></section>
<section><h2>Испытания с шумом</h2><div class="scroll"><table><thead><tr><th>Сценарий</th><th>Прогоны</th><th>Тревога</th><th>Подтверждение деградации</th></tr></thead>
<tbody>@rows</tbody></table></div>
<p>В таблице учтены события за весь прогон. При отказе калибровки диагноз недоступен. При восстановлении предшествующая тревога сохраняется в истории.</p>
<a href="results/noise.csv">Все прогоны</a> · <a href="results/tests.txt">Тесты</a> · <a href="README_RU.md">Описание</a></section>
<p>Исследовательская модель. Эти испытания не устанавливают точность на реальных двигателях.</p></main>
<script>
const data=@data,canvas=document.querySelector('canvas'),slider=document.querySelector('input');
let mode='loss';
const labels={calibration:'калибровка',skipped:'нет данных для вывода',nominal:'в пределах модели',warning:'предупреждение',insufficient_evidence:'недостаточно данных',consistent_with_degradation:'согласуется с деградацией',sensor_fault_suspected:'подозрение на ошибку датчика',channel_disagreement:'расхождение каналов'};
function draw(){
 const a=data[mode],w=canvas.clientWidth,h=240,z=devicePixelRatio||1;
 canvas.width=w*z;canvas.height=h*z;const c=canvas.getContext('2d');c.scale(z,z);
 const x=t=>34+(w-63)*t/40,y=v=>207-v*31;
 c.font='12px system-ui';c.fillStyle='#455b72';
 for(let i=0;i<=6;i+=2){c.fillText(i+'%',0,y(i)+4);c.fillStyle='#e4ebef';c.fillRect(34,y(i),w-62,1);c.fillStyle='#455b72'}
 for(let i=0;i<=40;i+=10)c.fillText(i+' с',x(i)-10,229);
 function line(get,color){c.beginPath();let started=false;for(const row of a){const v=get(row);if(v===null){started=false;continue}c[started?'lineTo':'moveTo'](x(row[0]),y(v));started=true}c.strokeStyle=color;c.lineWidth=2;c.stroke()}
 c.fillStyle='#9cddd7';for(const [t,v,band] of a)if(band)c.fillRect(x(t),y(band[1]),Math.max(1,w/799),31*(band[1]-band[0]));
 c.setLineDash([5,4]);line(r=>mode==='loss'?4*Math.min(1,Math.max(0,(r[0]-24)/5)):0,'#995811');c.setLineDash([]);line(r=>r[1],'#04635e');
 const [t,v,,s]=a[slider.value];c.fillStyle='#244e88';c.fillRect(x(t),10,1,198);
 document.querySelector('output').textContent=t.toFixed(2)+' с · '+(labels[s]||s)+' · '+(v==null?'оценки нет':v.toFixed(2)+'%');
 for(const b of document.querySelectorAll('button'))b.setAttribute('aria-pressed',String(b.id===mode))}
for(const b of document.querySelectorAll('button'))b.onclick=()=>{mode=b.id;draw()};
slider.oninput=draw;window.onresize=draw;draw()
</script></html>"""
    text = (text.replace("@delay", str(improved["detection_delay_s"]).replace(".", ","))
            .replace("@old", str(base["both_channels_s"]).replace(".", ","))
            .replace("@new", str(improved["both_channels_s"]).replace(".", ","))
            .replace("@rows", "".join(rows)).replace("@data", json.dumps(data, allow_nan=False)))
    (root / "report.html").write_text(text, encoding="utf-8")


if __name__ == "__main__":
    render()

