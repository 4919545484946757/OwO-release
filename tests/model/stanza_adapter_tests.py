import io
import runpy
import sys
from pathlib import Path
from types import SimpleNamespace


adapter = runpy.run_path(str(Path(sys.argv[1]) / "tools" / "stanza_dependency_worker.py"))


class FixturePipeline:
    def __init__(self):
        self.processors = {"tokenize": SimpleNamespace(process=lambda text: {"text": text})}

    def bulk_process(self, docs, processors):
        assert processors == ["pos", "lemma", "depparse"]
        return [SimpleNamespace(sentences=[SimpleNamespace(words=[
            SimpleNamespace(id=1, text=doc["text"], upos="VERB", head=0, deprel="root")
        ])]) for doc in docs]


texts = ["学生已经参加会议", "支付这些劫匪的账单"]
test_request = "\t".join(text.encode().hex() for text in texts).encode() + b"\n"
source = io.BytesIO(test_request + b"68656c6c6f\n" + test_request)
output = io.BytesIO()
adapter["serve"](FixturePipeline(), source, output)
expected = b"OK\t" + b"\t".join(b"0,root," + text.encode().hex().encode() for text in texts)
assert output.getvalue().splitlines() == [b"OWOSYN1", expected, b"ERR", expected]
