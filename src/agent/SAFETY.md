# gr.agent: Before you use

gr.agent asks an artificial intelligence (AI) to write or explain patches. It helps a lot, but it can be wrong while sounding sure. You decide.

- **Protect your ears.** Turn the volume down before you switch audio on in a new patch.
- **Save first, then read.** A created patch starts working as soon as it appears. Save your work and look at what was made.
- **Know what leaves your computer.** With a cloud AI, your request, the parts of the patch involved and any image you attach are sent to a company. Do not include passwords, personal data or confidential material. The badge at the top says where requests go.
- **Look at an image before you send it.** An image goes with everything it shows: names, faces, messages, other windows. Do not attach what you may not share. gr.agent deletes its own copy after use, but the AI tool or the service may keep one.
- **Be careful with other people's patches.** Text inside them may try to give orders to the AI (prompt injection).
- **Allow risky boxes only if you understand them.** gr.agent does not create patches that can run programs, change files or use the network without your permission (the gear chooses how). Its list of risky objects cannot catch everything.
- **Check the explanations.** An explanation can be wrong. No warning does not mean the patch is correct.
- **Costs and rules.** The quotas, prices and terms of your account apply, and so do the rules of your school or workplace. Say that you used AI when asked to.

## What gr.agent does to limit the AI

- The AI is asked only for text. It is given no tools: `claude` runs with none, `opencode` with an agent that denies everything (gr.agent checks it before sending), `gemini` with a policy that denies every tool (as documented by Gemini CLI, not verified here), Ollama and OpenAI-compatible servers offer none.
- A request is stopped if a tool is executed anyway.
- `claude` is also told not to attach files: without that it would read any file the text names with `@path`, patches included.
- An attached image goes inside the request, put there by gr.agent or by the command line tool. No AI gets a tool or a permission to read it. Where that is not possible (`agy`), or the model is known not to see images (`opencode`, Ollama), nothing is sent.
- The image is drawn again before it is kept, which leaves out metadata such as where a photo was taken. It waits in a private file of the settings folder, deleted once used, on `/new` and when the helper ends. The conversations gr.agent saves only note that there was an image. `opencode` and `gemini` keep their own history, which may include it.
- `agy` keeps its own tools and cannot be fully restricted: it must be allowed with `/trust agy`.
- A program set in `command` runs as you wrote it, with your permissions.
- An API key is sent only to `api.openai.com` (`OPENAI_API_KEY`) or to a server whose `api_key_env` names it.
- These measures reduce risks. They do not remove them.

## Learn more

- [CERT.br: Artificial Intelligence booklet (in Portuguese)](https://cartilha.cert.br/fasciculos/ia/fasciculo-ia.pdf)
- [OWASP: prompt injection](https://genai.owasp.org/llmrisk/llm01-prompt-injection/)
- [OWASP: risks of applications with AI agents](https://genai.owasp.org/resource/owasp-top-10-for-agentic-applications-for-2026/)

This notice in other languages: `locales/` (send `[prompt /safety pt-BR(`, or choose with `"ui_lang"` in config.json).
To add a language, copy `locales/en.json` to `locales/<code>.json` and translate it.
