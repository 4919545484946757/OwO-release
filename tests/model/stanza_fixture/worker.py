"""Isolated fixture for the private Stanza transport; no model or network."""
import sys
import time

def respond(message):
    sys.stdout.buffer.write(message.encode("ascii") + b"\n")
    sys.stdout.buffer.flush()


respond("OWOSYN1")
for line in sys.stdin:
    texts = [bytes.fromhex(item).decode("utf-8") for item in line.rstrip("\n").split("\t")]
    if texts[0] == "超时测测试试":
        time.sleep(0.15)
    if texts[0] == "坏树测测试试":
        respond("OK\tbad")
        continue
    trees = []
    for text in texts:
        if text == "中国大陆的事":
            trees.append("2,nmod," + "中国".encode().hex() + ";0,root," +
                         "大陆".encode().hex() + ";2,dep," + "的事".encode().hex())
        else:
            trees.append("0,root," + text.encode().hex())
    respond("OK\t" + "\t".join(trees))
