# Thin aliases for the harness (python -m harness ...). Run from the repo root on the build host.
# Every target is one harness command; see harness/README.md.

PY      ?= python3
H       := $(PY) -m harness
RANDOM  ?= 0
SEED    ?= 1
ARGS    ?=

.PHONY: help build plan test unit ladder spec smoke qtest models crosscheck baremetal boot linux \
        inject inject-check report

help:
	@echo "make build        build every stale component (scripts/build_*.sh)"
	@echo "make plan         show which components are stale and why"
	@echo "make test         python unit tests + ladder stage 0 (spec)"
	@echo "make ladder       climb the whole bring-up ladder; stops at the first failure"
	@echo "make crosscheck   directed vectors on every model (RANDOM=N SEED=S for more)"
	@echo "make <stage>      one stage: spec smoke qtest models crosscheck baremetal boot linux"
	@echo "make inject       every mutation and fault-injection experiment"
	@echo "make report       markdown report + aggregate of all ladder runs in results/ladder"
	@echo "ARGS='...'        extra harness options, e.g. ARGS='--trace --keep-going'"

build:
	$(H) build $(ARGS)

plan:
	$(H) build --plan

unit:
	$(PY) -m pytest -q harness/tests tools/regmap/tests vectors/tests

test: unit
	$(H) inject --check
	$(H) run spec

ladder:
	$(H) ladder --random $(RANDOM) --seed $(SEED) $(ARGS)

spec smoke qtest models baremetal boot linux:
	$(H) run $@ $(ARGS)

crosscheck:
	$(H) run crosscheck --random $(RANDOM) --seed $(SEED) $(ARGS)

inject:
	$(H) inject --all $(ARGS)

inject-check:
	$(H) inject --check

report:
	$(H) report results/ladder
