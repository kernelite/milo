# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

.PHONY: test-host clean-tests

test-host: $(HOST_TEST_BIN) $(HOST_COV_BIN)
	@mkdir -p $(REPORTS_DIR)
	@echo "[TEST-HOST] Running ASan/UBSan test suite..."
	./$(HOST_TEST_BIN)
	@echo "[COVERAGE] Capturing gcov traces and XML test report..."
	@find $(HOST_COV_DIR) -name '*.gcda' -delete
	./$(HOST_COV_BIN) -r xml -o $(REPORTS_DIR)/test_report.xml
	@echo "[GCOVR] Generating terminal summary, HTML dashboard, and CI XML artifacts..."
	gcovr -j $(NPROC) -r . --object-directory $(HOST_COV_DIR) --filter 'kernel/' \
		--txt \
		--html-details $(REPORTS_DIR)/coverage_report.html \
		--cobertura $(REPORTS_DIR)/cobertura.xml \
		--jacoco $(REPORTS_DIR)/jacoco.xml
	@echo "Test and coverage reports generated in $(REPORTS_DIR)/"

clean-tests:
	rm -rf $(HOST_BUILD_DIR) $(HOST_COV_DIR)