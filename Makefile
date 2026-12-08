IMAGE ?= qwen4-basalt:sm89
ALL_IN_ONE_IMAGE ?= qwen4-basalt:sm89-all-in-one
PLATFORM ?= linux/amd64
PORT ?= 18080

.PHONY: build build-all-in-one verify-image pack up down logs smoke-test unload colab-up colab-status colab-logs colab-rotate-key colab-url colab-down test governance check

build:
	docker buildx build --platform $(PLATFORM) --target runtime --load -t $(IMAGE) .

build-all-in-one:
	docker buildx build --platform $(PLATFORM) --target all-in-one --load -t $(ALL_IN_ONE_IMAGE) .

verify-image:
	bash scripts/verify-single-layer.sh $(IMAGE)

pack:
	QWEN4_IMAGE=$(IMAGE) docker compose run --rm qwen4 qwen4-ctl build-pack --out /models/Qwen4-35B-A3B-Q4_K_M.basalt

up:
	QWEN4_IMAGE=$(IMAGE) docker compose up -d

down:
	docker compose down

logs:
	docker compose logs -f qwen4

smoke-test:
	QWEN4_IMAGE=$(IMAGE) docker compose exec qwen4 qwen4-ctl smoke-test --url http://127.0.0.1:$(PORT)

unload:
	QWEN4_IMAGE=$(IMAGE) docker compose exec qwen4 qwen4-ctl unload --url http://127.0.0.1:$(PORT)

colab-up:
	bash scripts/colab-l4-service.sh up

colab-status:
	bash scripts/colab-l4-service.sh status

colab-logs:
	bash scripts/colab-l4-service.sh logs

colab-rotate-key:
	bash scripts/colab-l4-service.sh rotate-key

colab-url:
	bash scripts/colab-l4-service.sh url

colab-down:
	bash scripts/colab-l4-service.sh down

test:
	uv run --with pytest pytest -v

governance:
	node scripts/governance/verify-doc-budgets.mjs
	node scripts/governance/verify-agent-notes.mjs
	node scripts/governance/verify-md-links.mjs

check: test governance
