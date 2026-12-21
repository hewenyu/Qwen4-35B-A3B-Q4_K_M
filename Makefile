IMAGE ?= qwen4-basalt:sm89
ALL_IN_ONE_IMAGE ?= qwen4-basalt:sm89-all-in-one
PLATFORM ?= linux/amd64
PORT ?= 18080
BUILD_DIR ?= build

.PHONY: build-cpp test build build-all-in-one verify-image up down logs smoke-test colab-up colab-watchdog colab-pool-up colab-pool-start colab-key-create colab-key-list colab-status colab-logs colab-down governance check

build-cpp:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD_DIR) -j4

test: build-cpp
	ctest --test-dir $(BUILD_DIR) --output-on-failure -V

build:
	docker buildx build --platform $(PLATFORM) --target runtime --load -t $(IMAGE) .

build-all-in-one:
	docker buildx build --platform $(PLATFORM) --target all-in-one --load -t $(ALL_IN_ONE_IMAGE) .

verify-image:
	bash scripts/verify-single-layer.sh $(IMAGE)

up:
	QWEN4_IMAGE=$(IMAGE) docker compose up -d

down:
	docker compose down

logs:
	docker compose logs -f qwen4

smoke-test:
	curl -fsS "http://127.0.0.1:$(PORT)/health" && echo ""
	curl -fsS "http://127.0.0.1:$(PORT)/v1/messages" \
		-H "Content-Type: application/json" \
		-H "anthropic-version: 2023-06-01" \
		-d '{"model":"Qwen4-35B-A3B","max_tokens":32,"messages":[{"role":"user","content":"Reply with READY."}]}' && echo ""

colab-up:
	bash scripts/colab-l4-service.sh up

colab-watchdog:
	bash scripts/colab-l4-service.sh watchdog

colab-pool-up:
	bash scripts/colab-l4-service.sh pool-up --count 2

colab-pool-start:
	bash scripts/colab-l4-service.sh pool-start

colab-key-create:
	bash scripts/colab-l4-service.sh key-create --label claude-code

colab-key-list:
	bash scripts/colab-l4-service.sh key-list

colab-status:
	bash scripts/colab-l4-service.sh status

colab-logs:
	bash scripts/colab-l4-service.sh logs

colab-down:
	bash scripts/colab-l4-service.sh down

governance:
	node scripts/governance/verify-doc-budgets.mjs
	node scripts/governance/verify-agent-notes.mjs
	node scripts/governance/verify-md-links.mjs

check: test governance
