#ifndef CROFFICE_ENGINE_CHART_XML_H_
#define CROFFICE_ENGINE_CHART_XML_H_

#include "crOffice/engine/model.h"

namespace croffice::ooxml::chart_xml {

Node* Child(Node* parent, std::string_view tag);
Node* Before(Node* parent, std::string_view tags);
Node* Element(Node* parent, std::string_view tag, std::string_view following = {});
Node* Foreign(Node* parent, std::string tag, const std::string& uri, Node* before = nullptr);
std::string NewPart(Package& pkg, const std::string& directory_of, std::string_view stem, std::string_view extension = ".xml");
bool LinkPart(Model& model, const std::string& owner, Node* reference, const std::string& rel_ns,
              const std::string& role, const std::string& target, std::string_view attribute = "id", bool external = false);
std::string LinkedPart(Package& pkg, const std::string& owner, Node* ref, const char* role);
std::string CopyPeer(Model& model, const std::string& source, const std::string& stem);
// Create an editable column or pie chart with caches and its own embedded workbook.
bool CreateEmbeddedChart(Model& model, const std::string& owner, Node* ref, const std::string& rel_ns,
                         const std::string& drawing_ns, std::string_view type, const WordChartData& data,
                         const ChartPresentation& display, std::map<std::string, std::string>& replacements);
bool WritePieIcons(Model& model, const std::string& part, const std::map<size_t, std::string>& icons,
                   const std::map<std::string, std::string>& pngs, std::map<std::string, std::string>& replacements);
void AddAxes(Node* plot, Node* bars);
void SetPresentation(Node* chart, const ChartPresentation& edit, const std::string& drawing_ns);
bool SetLegendText(Node* chart, const ChartLegendText& edit, const std::string& drawing_ns);
bool SetPaintAlpha(Node* paint, int alpha);
bool SetSeriesFill(Node* group, const ChartSeriesFill& fill, const std::string& drawing_ns);
Node* SeriesById(Node* group, uint32_t id);
bool SetChartDetails(Node* group, const ChartPresentation& edit);

}  // namespace croffice::ooxml::chart_xml
#endif
