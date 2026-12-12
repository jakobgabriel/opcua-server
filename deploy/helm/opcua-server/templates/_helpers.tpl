{{- define "opcua-server.name" -}}
{{- default .Chart.Name .Values.nameOverride | trunc 63 | trimSuffix "-" }}
{{- end }}

{{- define "opcua-server.fullname" -}}
{{- if .Values.fullnameOverride }}
{{- .Values.fullnameOverride | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- $name := default .Chart.Name .Values.nameOverride }}
{{- if contains $name .Release.Name }}
{{- .Release.Name | trunc 63 | trimSuffix "-" }}
{{- else }}
{{- printf "%s-%s" .Release.Name $name | trunc 63 | trimSuffix "-" }}
{{- end }}
{{- end }}
{{- end }}

{{- define "opcua-server.labels" -}}
helm.sh/chart: {{ printf "%s-%s" .Chart.Name .Chart.Version | replace "+" "_" }}
{{ include "opcua-server.selectorLabels" . }}
app.kubernetes.io/version: {{ .Values.image.tag | default .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
{{- end }}

{{- define "opcua-server.selectorLabels" -}}
app.kubernetes.io/name: {{ include "opcua-server.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
{{- end }}

{{- define "opcua-server.serviceAccountName" -}}
{{- if .Values.serviceAccount.create }}
{{- default (include "opcua-server.fullname" .) .Values.serviceAccount.name }}
{{- else }}
{{- default "default" .Values.serviceAccount.name }}
{{- end }}
{{- end }}

{{- define "opcua-server.configMapName" -}}
{{- .Values.existingConfigMap | default (printf "%s-config" (include "opcua-server.fullname" .)) }}
{{- end }}

{{- define "opcua-server.secretName" -}}
{{- .Values.existingSecret | default (printf "%s-env" (include "opcua-server.fullname" .)) }}
{{- end }}

{{/* true when the gateway (config.hub) is enabled */}}
{{- define "opcua-server.gateway" -}}
{{- if and (not .Values.existingConfigMap) (hasKey .Values.config "hub") }}true{{- end }}
{{- end }}

{{/* "true" when config layers are mounted at /etc/opcua-server/conf.d */}}
{{- define "opcua-server.hasOverrides" -}}
{{- if or .Values.configOverrides .Values.existingConfigOverridesConfigMap }}true{{ end -}}
{{- end -}}
