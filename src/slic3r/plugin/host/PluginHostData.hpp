#pragma once

#include <pybind11/pybind11.h>

namespace Slic3r {

class Model;
class ModelObject;
class ModelVolume;
class ModelInstance;
class Print;
class PrintObject;
class PrintRegion;
class Layer;
class LayerRegion;
class ExtrusionPath;
class ExtrusionLoop;
class ExtrusionMultiPath;
class ExtrusionEntityCollection;

// orca.host value types a script can construct on its own, plus the slicing graph a
// pipeline plugin reads and writes during execute(ctx).
void register_host_data(pybind11::module_& host);

// Hand live objects to a script. The cast has to happen in the translation unit that
// registered the type, otherwise MSVC does not treat the two type_info records as equal.
void publish_model_fixture(pybind11::dict& globals, Model* model, ModelObject* object, ModelVolume* volume, ModelInstance* instance);
void publish_slicing_fixture(pybind11::dict& globals, Print* print, PrintObject* print_object, Layer* layer, Layer* upper,
                             LayerRegion* region, PrintRegion* print_region, ExtrusionPath* path, ExtrusionLoop* loop,
                             ExtrusionMultiPath* multi, ExtrusionEntityCollection* collection);

} // namespace Slic3r
