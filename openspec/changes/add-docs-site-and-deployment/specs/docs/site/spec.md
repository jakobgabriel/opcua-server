# Spec Delta

## Purpose

A browsable, searchable documentation site generated from `docs/`.

## ADDED Requirements

### Requirement: Content
The site SHALL contain every Markdown page of `docs/`, grouped into Getting started, Concepts
(architecture, protocols, methods), Gateway (bridges, connectors, Sparkplug B, PubSub),
Reference (REST and WebSocket API, configuration, security), Deployment (Docker, Docker Compose,
Kubernetes, Helm, production checklist) and Development.

#### Scenario: Every page is reachable
- **WHEN** the site is built
- **THEN** each file in `docs/*.md` and `docs/*/*.md` is a page in the sidebar

### Requirement: Build without broken links
The site build SHALL fail on broken internal links and anchors.

#### Scenario: Broken link
- **WHEN** a page links to a missing page
- **THEN** `npm run build` in `website/` fails

### Requirement: Published from main
A workflow SHALL build the site on pull requests that touch `docs/` or `website/`, and deploy it
to GitHub Pages on pushes to `main`.

#### Scenario: Push to main
- **WHEN** a commit that changes `docs/` lands on `main`
- **THEN** the Pages site shows the change
