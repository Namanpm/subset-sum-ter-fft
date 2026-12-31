# JPDC manuscript package (Phase 6)

The submission package for the Journal of Parallel and Distributed Computing:
a parallel exact three-list modular join (ARWLF) evaluated on a hybrid CPU.
Nothing here has been submitted.

| File | What it is |
|---|---|
| `manuscript_jpdc.tex`, `manuscript_jpdc.pdf` | The manuscript (Elsevier `elsarticle`, `preprint,review,12pt`) and its compiled PDF. |
| `references_jpdc.bib` | Bibliography: verified entries from `../references.bib` plus eight checked on 2026-12-31. |
| `generated/numbers.tex` | One LaTeX macro per number in the text. Generated; do not edit. |
| `generated/tables.tex` | The ten tables. Generated; do not edit. |
| `generated/provenance.json` | For each value: source files (path, SHA-256, size) and derivation. |
| `figures/fig_*.pdf`, `fig_*.png` | The five figures (vector PDF for LaTeX, 300-dpi PNG). |
| `highlights.txt` | 3-5 highlights of at most 85 characters each (Elsevier upload file). Generated. |
| `cover_letter.txt` | Cover letter. Generated, so its numbers match the manuscript. |
| `zenodo_checklist.md` | Files and SHA-256 values for the new Zenodo version, plus the Elsevier submission checklist. Generated. |
| `build_jpdc_artifacts.py` | Writes all generated files and figures from the recorded results. |
| `audit_jpdc.py` | Read-only consistency audit (see below). |

## Rule: no hand-typed numbers

Every measured or derived number in the manuscript is a macro from
`generated/numbers.tex`. `build_jpdc_artifacts.py` computes each one from
`results/` (JSONL records, guard CSVs, READMEs), the pinned kernel sources,
or a committed project document (`PHASE_PLANS.txt`, `AGENTS.md`,
`paper/SUBMISSION_NOTES.md`). The audit fails if a numeral is typed into
the text; in math only the digits 0, 1 and 2 are allowed.

## Rebuild, compile, audit

From the repository root, in PowerShell. Figures need matplotlib, which is
in the user site of `C:\Program Files\Python312\python.exe`; the other steps
need only the standard library.

```powershell
& 'C:\Program Files\Python312\python.exe' -E -P paper\jpdc\build_jpdc_artifacts.py
Set-Location paper\jpdc
pdflatex --disable-installer -interaction=nonstopmode manuscript_jpdc.tex
bibtex manuscript_jpdc
pdflatex --disable-installer -interaction=nonstopmode manuscript_jpdc.tex
pdflatex --disable-installer -interaction=nonstopmode manuscript_jpdc.tex
& 'C:\Users\naman\.cache\codex-runtimes\codex-primary-runtime\dependencies\python\python.exe' -I audit_jpdc.py
```

`--disable-installer` stops MiKTeX from installing missing packages on the
fly; every package the manuscript uses is already installed.
`python build_jpdc_artifacts.py --check` compares the generated text files
with a fresh build without writing anything.

The audit checks that:
- the generated files equal a fresh build and the sources still match
  their recorded SHA-256 values;
- independent code re-derives the headline numbers from the raw records,
  and they equal the values stated in the result READMEs;
- no numeral is typed into the text;
- the abstract has at most 250 words and no citation, and the highlights
  are within their limits;
- every number in the highlights and the cover letter is a generated value;
- citations, labels, figures and macros resolve, and the declarations are
  present, with the AI declaration last before the references;
- the frozen kernel files match their pins (`git diff ter2_root/frozen`
  is empty) and the protected PDF/TeX files are unchanged;
- the LaTeX log has no undefined references.

## Before submitting

- Paste the reserved Zenodo version DOI into `\ZenodoLink`
  (`manuscript_jpdc.tex` preamble), recompile and rerun the audit.
- Confirm the AI tool names and versions in the Methods subsection and
  the declaration. Elsevier asks for the tool, version and developer.
- Read the whole PDF. The declarations state that the author reviewed the
  content and takes responsibility for it.
- Commit the Phase 4a and Phase 5 results, which the manuscript cites,
  and push `main`.

## Note for the TALG validator

`../validate_docx_only.py` in its strict local mode requires the
repository's PDF/TeX set to equal its 42-file inventory. The new `.tex` and
`.pdf` files here are therefore reported as added. The 42 protected files
themselves are unchanged (`audit_jpdc.py` checks their hashes).
