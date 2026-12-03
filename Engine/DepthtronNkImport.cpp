/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <Python.h>

#include <cmath>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include "Engine/AppInstance.h"
#include "Engine/AppManager.h"
#include "Engine/CreateNodeArgs.h"
#include "Engine/DepthtronNkParser.h"
#include "Engine/EffectInstance.h"
#include "Engine/KnobTypes.h"
#include "Engine/Node.h"
#include "Engine/ProjectPrivate.h"

NATRON_NAMESPACE_ENTER

namespace {

QString
knobText(const DepthtronNk::Knobs& knobs, const std::string& key)
{
    const auto found = knobs.find(key);
    return found == knobs.end() ? QString() : QString::fromUtf8(found->second.c_str());
}

bool
setNumericKnob(const NodePtr& node, const std::string& name, const QString& text)
{
    const auto knob = std::dynamic_pointer_cast<KnobDoubleBase>(node->getKnobByName(name));
    if (!knob) {
        return false;
    }
    const QStringList words = text.simplified().split(QLatin1Char(' '));
    std::vector<double> values;
    for (const QString& word : words) {
        bool ok;
        const double value = word.toDouble(&ok);
        if (!ok || !std::isfinite(value)) {
            return false;
        }
        values.push_back(value);
    }
    const int dimensions = knob->getDimension();
    if (values.size() != 1 && values.size() != static_cast<std::size_t>(dimensions)) {
        return false;
    }
    for (int i = 0; i < dimensions; ++i) {
        knob->setValue(values.size() == 1 ? values.front() : values[i], ViewSpec::all(), i);
    }
    return true;
}

bool
setChoiceKnob(const NodePtr& node, const std::string& name, const std::string& value)
{
    const auto knob = std::dynamic_pointer_cast<KnobChoice>(node->getKnobByName(name));
    if (!knob || !knob->hasOption_mt_safe(value)) {
        return false;
    }
    knob->setValueFromID(value, 0, true);
    return true;
}

QString
mediaPath(const QString& text, const QDir& directory)
{
    // Import only literal paths. Nuke substitutions are not evaluated by Depthtron.
    if (text.isEmpty() || text.contains(QLatin1Char('[')) || text.contains(QLatin1Char('$')) ||
        text.contains(QLatin1Char('\r')) || text.contains(QLatin1Char('\n'))) {
        return QString();
    }
    return QDir::isRelativePath(text) ? directory.absoluteFilePath(text) : text;
}

bool
parseFormat(const QString& text, Format* output)
{
    // Nuke stores width, height, a four-coordinate window, pixel aspect, then the name.
    const QStringList fields = text.simplified().split(QLatin1Char(' '));
    if (fields.size() < 7) {
        return false;
    }
    bool widthOk, heightOk, aspectOk;
    const int width = fields[0].toInt(&widthOk);
    const int height = fields[1].toInt(&heightOk);
    const double aspect = fields[6].toDouble(&aspectOk);
    if (!widthOk || !heightOk || !aspectOk || width <= 0 || height <= 0 ||
        !std::isfinite(aspect) || aspect <= 0) {
        return false;
    }
    *output = Format(0, 0, width, height, fields.mid(7).join(QLatin1Char(' ')).toStdString(), aspect);
    return true;
}

struct NodeType
{
    const char* plugin;
    std::map<std::string, std::string> numericKnobs;
};

const std::map<std::string, NodeType> nodeTypes = {
    {"Read", {PLUGINID_NATRON_READ, {}}},
    {"Write", {PLUGINID_NATRON_WRITE, {}}},
    {"Dot", {PLUGINID_NATRON_DOT, {}}},
    {"Viewer", {PLUGINID_NATRON_VIEWER, {}}},
    {"Constant", {"net.sf.openfx.ConstantPlugin", {{"color", "color"}}}},
    {"Merge2", {"net.sf.openfx.MergePlugin", {{"mix", "mix"}}}},
    {"Grade", {"net.sf.openfx.GradePlugin", {
        {"blackpoint", "blackPoint"}, {"whitepoint", "whitePoint"}, {"black", "black"},
        {"white", "white"}, {"multiply", "multiply"}, {"add", "offset"},
        {"gamma", "gamma"}, {"mix", "mix"}
    }}},
    {"Transform", {"net.sf.openfx.TransformPlugin", {
        {"translate", "translate"}, {"scale", "scale"}, {"center", "center"}
    }}},
};

bool
applyKnob(const NodePtr& node, const NodeType& type, const std::string& nodeClass,
          const std::string& key, const QString& value)
{
    static const std::set<std::string> metadata = {
        "name", "xpos", "ypos", "inputs", "selected", "postage_stamp", "hide_input"
    };
    if (metadata.count(key)) {
        return true;
    }
    if (key == "file" && (nodeClass == "Read" || nodeClass == "Write")) {
        return true; // The file knob was set when the reader or writer was created.
    }
    if (key == "label") {
        const auto label = std::dynamic_pointer_cast<KnobString>(node->getKnobByName(kUserLabelKnobName));
        if (label) {
            label->setValue(value.toUtf8().constData());
        }
        return static_cast<bool>(label);
    }
    if (key == "disable") {
        const auto disable = std::dynamic_pointer_cast<KnobBool>(node->getKnobByName(kDisableNodeKnobName));
        const QString flag = value.toLower();
        if (disable && (flag == QLatin1String("true") || flag == QLatin1String("false") ||
                        flag == QLatin1String("1") || flag == QLatin1String("0"))) {
            disable->setValue(flag == QLatin1String("true") || flag == QLatin1String("1"));
            return true;
        }
        return false;
    }
    if (nodeClass == "Merge2" && key == "operation") {
        return setChoiceKnob(node, "operation", value.toStdString());
    }
    const auto mapped = type.numericKnobs.find(key);
    return mapped != type.numericKnobs.end() && setNumericKnob(node, mapped->second, value);
}

int
natronInput(const NodePtr& node, const DepthtronNk::Node& entry, int nkInput)
{
    const bool merge = entry.type == "Merge2";
    const bool mask = nkInput == entry.firstOptionalInput ||
                      (merge && entry.firstOptionalInput < 0 && nkInput == 2);
    if (!merge && !mask) {
        return nkInput;
    }
    // Nuke Merge2 serializes connections in B, A, mask order.
    if (!mask && nkInput > 1) {
        return -1;
    }
    for (int i = 0; i < node->getNInputs(); ++i) {
        if (mask ? node->getEffectInstance()->isInputMask(i) : node->getInputLabel(i) == (nkInput == 0 ? "B" : "A")) {
            return i;
        }
    }
    return -1;
}

} // namespace

void
Project::loadNkProjectInternal(const QString& filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        throw std::runtime_error(tr("파일을 열 수 없습니다 (%1)").arg(file.errorString()).toStdString());
    }
    constexpr qint64 maxScriptBytes = 64 * 1024 * 1024;
    const QByteArray data = file.read(maxScriptBytes + 1);
    if (file.error() != QFileDevice::NoError || data.size() > maxScriptBytes) {
        throw std::runtime_error(tr(".nk 파일을 읽을 수 없거나 64MB를 초과합니다.").toStdString());
    }
    std::istringstream source(std::string(data.constData(), static_cast<std::size_t>(data.size())));
    const DepthtronNk::Script script = DepthtronNk::parse(source);
    const AppInstancePtr app = getApp();
    const QDir directory = QFileInfo(filePath).absoluteDir();
    QStringList warnings;
    for (const auto& warning : script.warnings) {
        warnings.append(QString::fromUtf8(warning.c_str()));
    }

    bool firstOk, lastOk, fpsOk;
    const int first = knobText(script.root, "first_frame").toInt(&firstOk);
    const int last = knobText(script.root, "last_frame").toInt(&lastOk);
    const double fps = knobText(script.root, "fps").toDouble(&fpsOk);
    const QString format = knobText(script.root, "format");
    if (!format.isEmpty()) {
        Format importedFormat;
        if (parseFormat(format, &importedFormat)) {
            setAutoSetProjectFormatEnabled(false);
            setProjectDefaultFormat(importedFormat);
        } else {
            warnings.append(tr("프로젝트 포맷을 옮기지 못했습니다."));
        }
    }
    if (fpsOk && std::isfinite(fps) && fps > 0) {
        _imp->frameRate->setValue(fps);
    }
    if (!knobText(script.root, "colorManagement").isEmpty() || !knobText(script.root, "OCIO_config").isEmpty()) {
        warnings.append(tr("색 관리는 현재 뎁스트론 설정을 사용합니다. 원본의 색 공간을 확인하세요."));
    }

    std::vector<NodePtr> converted(script.nodes.size());
    bool hasViewer = false;
    int imported = 0;
    for (std::size_t i = 0; i < script.nodes.size(); ++i) {
        const auto& entry = script.nodes[i];
        const auto type = nodeTypes.find(entry.type);
        const QString name = knobText(entry.knobs, "name");
        const QString description = name.isEmpty() ? QString::fromStdString(entry.type) : name;
        if (type == nodeTypes.end()) {
            warnings.append(tr("%1 (%2) 노드를 지원하지 않습니다.").arg(description, QString::fromStdString(entry.type)));
            continue;
        }
        if (entry.type == "Viewer" && app->isBackground()) {
            continue;
        }
        CreateNodeArgs args(type->second.plugin, shared_from_this());
        args.setProperty<bool>(kCreateNodeArgsPropSilent, true);
        args.setProperty<bool>(kCreateNodeArgsPropAutoConnect, false);
        args.setProperty<bool>(kCreateNodeArgsPropAddUndoRedoCommand, false);
        args.setProperty<bool>(kCreateNodeArgsPropSettingsOpened, false);
        if (!name.isEmpty()) {
            args.setProperty<std::string>(kCreateNodeArgsPropNodeInitialName, name.toStdString());
        }
        bool xOk, yOk;
        const int x = knobText(entry.knobs, "xpos").toInt(&xOk);
        const int y = knobText(entry.knobs, "ypos").toInt(&yOk);
        if (xOk && yOk) {
            args.setProperty<double>(kCreateNodeArgsPropNodeInitialPosition, x, 0);
            args.setProperty<double>(kCreateNodeArgsPropNodeInitialPosition, y, 1);
        }

        NodePtr node;
        if (entry.type == "Read" || entry.type == "Write") {
            const QString media = mediaPath(knobText(entry.knobs, "file"), directory);
            if (media.isEmpty()) {
                warnings.append(tr("%1의 파일 경로를 옮기지 못했습니다.").arg(description));
                continue;
            }
            node = entry.type == "Read" ? app->createReader(media.toStdString(), args)
                                        : app->createWriter(media.toStdString(), args);
        } else {
            node = app->createNode(args);
        }
        if (!node) {
            warnings.append(tr("%1 노드를 만들지 못했습니다.").arg(description));
            continue;
        }
        converted[i] = node;
        ++imported;
        hasViewer |= entry.type == "Viewer";
        for (const auto& knob : entry.knobs) {
            if (!applyKnob(node, type->second, entry.type, knob.first, QString::fromUtf8(knob.second.c_str()))) {
                warnings.append(tr("%1의 %2 값을 옮기지 못했습니다.").arg(description, QString::fromStdString(knob.first)));
            }
        }
        for (std::size_t input = 0; input < entry.inputs.size(); ++input) {
            const int upstream = entry.inputs[input];
            if (upstream < 0) {
                continue;
            }
            const int target = natronInput(node, entry, static_cast<int>(input));
            if (static_cast<std::size_t>(upstream) >= i || !converted[upstream] ||
                target < 0 || target >= node->getNInputs() || !node->connectInput(converted[upstream], target)) {
                warnings.append(tr("%1의 입력 %2를 연결하지 못했습니다.").arg(description).arg(static_cast<int>(input + 1)));
            }
        }
    }
    if (!script.nodes.empty() && imported == 0) {
        throw std::runtime_error(tr("지원하는 노드를 찾지 못했습니다.").toStdString());
    }
    if (firstOk || lastOk) {
        const int rangeFirst = firstOk ? first : 1;
        const int rangeLast = lastOk ? last : 100;
        if (rangeFirst <= rangeLast) {
            setFrameRange(rangeFirst, rangeLast);
        } else {
            warnings.append(tr("프로젝트의 프레임 범위가 올바르지 않습니다."));
        }
    }
    if (!app->isBackground() && !hasViewer) {
        createViewer();
    }
    if (!warnings.isEmpty()) {
        const QString summary = tr("%1개 항목을 확인하세요.").arg(warnings.size());
        const QString title = tr(".nk 가져오기");
        for (const QString& warning : warnings) {
            appPTR->writeToErrorLog_mt_safe(title, QDateTime::currentDateTime(), warning);
        }
        if (app->isBackground()) {
            for (const QString& warning : warnings) {
                std::cerr << warning.toStdString() << '\n';
            }
        } else {
            Dialogs::warningDialog(title.toStdString(),
                (summary + QLatin1Char('\n') + warnings.mid(0, 8).join(QLatin1Char('\n'))).toStdString());
        }
    }
}

NATRON_NAMESPACE_EXIT
