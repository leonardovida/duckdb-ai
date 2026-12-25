#!/usr/bin/env python3
"""Pin how replies in many languages become labels, booleans and scores. No network calls leave localhost."""
import json
import os
import re
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"

ROOT = Path(__file__).resolve().parents[2]

RUSSIAN = ["жалоба", "вопрос"]
CHINESE = ["投诉", "咨询"]
JAPANESE = ["クレーム", "質問"]
KOREAN = ["불만", "문의"]
GERMAN = ["überweisung", "rückgabe"]
FRENCH = ["écran", "clavier"]
PORTUGUESE = ["reclamação", "dúvida"]
TURKISH = ["şikayet", "iade"]
GREEK = ["λόγος", "ερώτηση"]
ARABIC = ["شكوى", "سؤال"]
HINDI = ["शिकायत", "प्रश्न"]
VIETNAMESE = ["đổi trả", "câu hỏi"]

# Labels, the reply, and the label in it. None is an error.
ONE_LABEL = [
    # Capital letters, and a name before the label.
    (RUSSIAN, "Жалоба.", "жалоба"),
    (RUSSIAN, "ЖАЛОБА", "жалоба"),
    (RUSSIAN, "**Категория:** Жалоба", "жалоба"),
    (RUSSIAN, "«Жалоба»", "жалоба"),
    (RUSSIAN, "Жалоба — клиент недоволен.", "жалоба"),
    (RUSSIAN, "Вопрос\n\nКлиент спрашивает.", "вопрос"),
    (RUSSIAN, "жалобами", None),
    (GERMAN, "Kategorie: „Überweisung“", "überweisung"),
    (FRENCH, "Catégorie\u00a0: Écran", "écran"),
    (FRENCH, "L’étiquette : «\u00a0écran\u00a0»", "écran"),
    # "é" as "e" and an accent.
    (FRENCH, "e\u0301cran", "écran"),
    (PORTUGUESE, "RECLAMAÇÃO", "reclamação"),
    (TURKISH, "Kategori: Şikayet", "şikayet"),
    (TURKISH, "İade", "iade"),
    (["sıcak", "soğuk"], "SICAK", "sıcak"),
    # These differ only in the dot.
    (["dış", "diş"], "Dış", "dış"),
    (["dış", "diş"], "Diş", "diş"),
    # The sigma at the end of a word.
    (GREEK, "Κατηγορία: Λόγοσ", "λόγος"),
    (VIETNAMESE, "Danh mục: Đổi trả", "đổi trả"),
    # Punctuation, quotes and brackets of these languages.
    (CHINESE, "类别：投诉", "投诉"),
    (CHINESE, "**类别**：投诉。", "投诉"),
    (CHINESE, "【投诉】", "投诉"),
    (CHINESE, "投诉（客户不满意）", "投诉"),
    (CHINESE, "投诉，因为客户不满意", "投诉"),
    (CHINESE, "投诉者", None),
    (JAPANESE, "カテゴリ：『クレーム』", "クレーム"),
    (KOREAN, "분류: 불만", "불만"),
    (ARABIC, "الفئة: شكوى", "شكوى"),
    (HINDI, "श्रेणी: शिकायत।", "शिकायत"),
    (["ร้องเรียน", "คำถาม"], "หมวดหมู่: ร้องเรียน", "ร้องเรียน"),
    (["שאלה", "תלונה"], "קטגוריה: תלונה", "תלונה"),
    # Labels with quotes, brackets or punctuation of their own.
    (["【緊急】", "【通常】"], "【緊急】。", "【緊急】"),
    (['"urgent"', "normal"], '"urgent": the server is down', '"urgent"'),
    (["Inc.", "Ltd."], "Inc.: the text says so", "Inc."),
]

# Labels, the reply, and all labels in it. None is an error.
SEVERAL_LABELS = [
    (RUSSIAN, "Жалоба, Вопрос", RUSSIAN),
    (RUSSIAN, "- Жалоба: клиент недоволен\n- Вопрос: где заказ", RUSSIAN),
    (RUSSIAN, '["Жалоба", "Вопрос"]', RUSSIAN),
    (RUSSIAN, "Категории: жалоба, вопрос", RUSSIAN),
    (CHINESE, "1、投诉\n2、咨询", CHINESE),
    (CHINESE, "1.投诉\n2.咨询", CHINESE),
    (CHINESE, "适用的标签：\n投诉\n咨询", CHINESE),
    (CHINESE, "投诉、咨询\n\n客户对服务不满意，并询问退款流程。", CHINESE),
    (JAPANESE, "・クレーム：遅い\n・質問：いつ届くか", JAPANESE),
    (ARABIC, "شكوى، سؤال", ARABIC),
    # "And".
    (GERMAN, "Überweisung und Rückgabe", GERMAN),
    (RUSSIAN, "жалоба и вопрос", RUSSIAN),
    (TURKISH, "şikayet ve iade", TURKISH),
    (KOREAN, "불만 및 문의", KOREAN),
    (CHINESE, "投诉以及咨询", CHINESE),
    (JAPANESE, "クレームと質問", JAPANESE),
    (ARABIC, "شكوى وسؤال", ARABIC),
    # An answer for every label.
    (GERMAN, "überweisung: ja\nrückgabe: nein", ["überweisung"]),
    (FRENCH, "écran : non\nclavier : oui", ["clavier"]),
    (PORTUGUESE, "Reclamação: sim; Dúvida: não", ["reclamação"]),
    (RUSSIAN, "жалоба: да\nвопрос: нет", ["жалоба"]),
    (CHINESE, "投诉：否\n咨询：否", []),
    (JAPANESE, "クレーム（はい）\n質問（いいえ）", ["クレーム"]),
    (HINDI, "शिकायत: हाँ\nप्रश्न: नहीं", ["शिकायत"]),
    (["ja", "nein", "vielleicht"], "ja: nein\nnein: nein\nvielleicht: ja", ["vielleicht"]),
    # An answer without a label.
    (GERMAN, "Keine.", []),
    (RUSSIAN, "Нет", []),
    (CHINESE, "无", []),
    (JAPANESE, "該当なし\n\nこの文章は別の話題です。", []),
    # A sentence that names the labels to deny them.
    (GERMAN, "Keine passt: Überweisung, Rückgabe", None),
    (FRENCH, "Aucune étiquette : écran, clavier", None),
    (RUSSIAN, "Ни одна метка не подходит: жалоба, вопрос", None),
    (CHINESE, "以上都不适用：投诉、咨询", None),
]

BOOLEANS = [
    ("Ja.", True),
    ("Nein, der Text handelt von Autos.", False),
    ("Oui", True),
    ("Non, le texte parle de livraison.", False),
    ("Sí.", True),
    ("Não.", False),
    ("Да", True),
    ("Ответ: нет", False),
    ("ДА, ТЕКСТ О ДЕНЬГАХ", True),
    ("是的，文本提到了付款。", True),
    ("答案：否。", False),
    ("「はい」", True),
    ("いいえ、違います。", False),
    ("아니요", False),
    ("نعم", True),
    ("लागू: नहीं", False),
    ("true。", True),
    ("False，因为文本是关于汽车的", False),
    ("Falsch", False),
    ("Yes/No: no", False),
    ("No or very little", False),
    # The start of another word or sentence, and a question that the reply only repeats.
    ("Ja der Text", None),
    ("Nosé", None),
    ("Noël", None),
    ("是否付款", None),
    ("Yes or no", None),
    ("Ja/Nein", None),
]

SCORES = [
    ("Оценка: 0.8", 0.8),
    ("Note\u00a0: 0,8", 0.8),
    ("评分：0.8。", 0.8),
    ("スコア：「0.8」", 0.8),
    ("점수: 0.8", 0.8),
    ("النتيجة: 0.8", 0.8),
    ("Оценка: 8/10", None),
]


def run(duckdb_path):
    calls = [("ai_classify", f"{{}}, {labels}", reply, expected) for labels, reply, expected in ONE_LABEL]
    calls += [("ai_classify_labels", f"{{}}, {labels}", reply, expected) for labels, reply, expected in SEVERAL_LABELS]
    calls += [
        ("ai_sentiment", "{}", "Тональность: Negative", "negative"),
        ("ai_sentiment", "{}", "情感：positive。", "positive"),
    ]
    calls += [("ai_filter", "{}, 'q'", reply, expected) for reply, expected in BOOLEANS]
    calls += [
        (name, "{}, 'q'", reply, expected) for name in ("ai_rerank", "ai_score") for reply, expected in SCORES[:-1]
    ]
    calls.append(("ai_rerank", "{}, 'q'", *SCORES[-1]))

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = self.rfile.read(int(self.headers["Content-Length"])).decode()
            reply = calls[int(re.search(r"case (\d+)", body)[1])][2]
            data = json.dumps(
                {"choices": [{"message": {"role": "assistant", "content": reply}, "finish_reason": "stop"}]}
            ).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(DUCKDB_AI_PROVIDER="openai", OPENAI_API_KEY="languages-mock-key")
    env.update(OPENAI_BASE_URL=f"http://127.0.0.1:{server.server_port}/v1")
    script = "LOAD ai;\n"
    for index, (name, arguments, _, _) in enumerate(calls):
        text = f"'case {index}'"
        script += f"SELECT {name}({arguments.format(text)}, on_error := 'null') AS v;\n"
    # The same label in another case is not a second label, in every script.
    duplicates = [["Жалоба", "жалоба"], ["Ü", "ü"], ["é", "e\u0301"]]
    try:
        process = subprocess.run(
            [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json"],
            input=script.encode(),
            capture_output=True,
            env=env,
            timeout=120,
        )
        assert process.returncode == 0, process.stderr.decode()
        output, results = process.stdout.decode().strip(), []
        while output:
            rows, end = json.JSONDecoder().raw_decode(output)
            results.append(rows[0]["v"])
            output = output[end:].lstrip()
        assert len(results) == len(calls), (len(results), len(calls))
        wrong = [
            (name, reply, "expected", expected, "got", result)
            for (name, _, reply, expected), result in zip(calls, results)
            if result != expected
        ]
        assert not wrong, "\n".join(map(str, wrong))
        for labels in duplicates:
            process = subprocess.run(
                [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json"],
                input=f"LOAD ai; SELECT ai_classify('case 0', {labels});".encode(),
                capture_output=True,
                env=env,
                timeout=60,
            )
            assert process.returncode != 0 and b"labels must be unique" in process.stderr, (labels, process.stderr)
    finally:
        server.shutdown()
        server.server_close()

    print(f"Reply languages smoke passed: {len(calls)} replies")


if __name__ == "__main__":
    run(ROOT / "build/release/duckdb")
