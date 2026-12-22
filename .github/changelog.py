import os, datetime
notes = open("NEXT.md", encoding="utf-8").read().strip() if os.path.exists("NEXT.md") else ""
notes = notes or "- New build"
tag = os.environ["TAG"]
text = open("changelog.md", encoding="utf-8").read()
if f"## {tag} " not in text:
    title, rest = text.split("\n", 1)
    day = datetime.date.today().isoformat()
    open("changelog.md", "w", encoding="utf-8").write(f"{title}\n\n## {tag} - {day}\n{notes}\n\n{rest.lstrip()}")
open("notes.md", "w", encoding="utf-8").write(notes + "\n")
