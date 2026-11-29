.PHONY: setup-hooks commit

setup-hooks:
	git config core.hooksPath .githooks
	chmod +x .githooks/pre-commit
	@echo "[HOOKS] Configured git core.hooksPath -> .githooks"

commit: quality
	MILO_MAKE_COMMIT=1 git commit