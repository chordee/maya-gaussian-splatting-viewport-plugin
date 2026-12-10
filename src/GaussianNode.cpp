#include "GaussianNode.h"
#include <maya/MFnTypedAttribute.h>
#include <maya/MFnNumericAttribute.h>
#include <maya/MFnStringData.h>
#include <maya/MGlobal.h>
#include <maya/MBoundingBox.h>
#include <maya/MDataHandle.h>
#include <maya/MViewport2Renderer.h>

MTypeId GaussianNode::typeId(0x00143AC0);
MString GaussianNode::typeName("gaussianSplatNode");
MString GaussianNode::drawDBClassification("drawdb/geometry/locator/gaussianSplat");
MString GaussianNode::drawRegistrantId("gaussianSplatDrawOverride");

MObject GaussianNode::aFilePath;
MObject GaussianNode::aSplatScale;
MObject GaussianNode::aOpacityMult;
MObject GaussianNode::aShDegree;
MObject GaussianNode::aSRGBToLinear;
MObject GaussianNode::aGamma;

void* GaussianNode::creator() {
    return new GaussianNode;
}

MStatus GaussianNode::initialize() {
    MFnTypedAttribute   tAttr;
    MFnNumericAttribute nAttr;
    MFnStringData       strData;

    MObject defaultStr = strData.create("");
    aFilePath = tAttr.create("filePath", "fp", MFnData::kString, defaultStr);
    tAttr.setKeyable(false);
    tAttr.setStorable(true);
    tAttr.setUsedAsFilename(true); // This tells Maya it's a file path

    aSplatScale = nAttr.create("splatScale", "ss", MFnNumericData::kFloat, 1.0);
    nAttr.setKeyable(true);
    nAttr.setMin(0.001); nAttr.setMax(1000.0);

    aOpacityMult = nAttr.create("opacityMult", "om", MFnNumericData::kFloat, 1.0);
    nAttr.setKeyable(true);
    nAttr.setMin(0.0); nAttr.setMax(10.0);

    aShDegree = nAttr.create("shDegree", "sd", MFnNumericData::kInt, 3);
    nAttr.setKeyable(true);
    nAttr.setMin(0); nAttr.setMax(3);

    aSRGBToLinear = nAttr.create("sRGBToLinear", "srl", MFnNumericData::kBoolean, true);
    nAttr.setKeyable(true);
    nAttr.setNiceNameOverride("sRGB To Linear");

    aGamma = nAttr.create("gamma", "gam", MFnNumericData::kFloat, 1.0);
    nAttr.setKeyable(true);
    nAttr.setMin(0.1); nAttr.setMax(5.0);

    MStatus s;
    s = addAttribute(aFilePath);      CHECK_MSTATUS_AND_RETURN_IT(s);
    s = addAttribute(aSplatScale);    CHECK_MSTATUS_AND_RETURN_IT(s);
    s = addAttribute(aOpacityMult);   CHECK_MSTATUS_AND_RETURN_IT(s);
    s = addAttribute(aShDegree);      CHECK_MSTATUS_AND_RETURN_IT(s);
    s = addAttribute(aSRGBToLinear);  CHECK_MSTATUS_AND_RETURN_IT(s);
    s = addAttribute(aGamma);         CHECK_MSTATUS_AND_RETURN_IT(s);

    return MS::kSuccess;
}

void GaussianNode::postConstructor() {
    // Locator default is usually enough
}

MStatus GaussianNode::compute(const MPlug& plug, MDataBlock& block) {
    return MS::kUnknownParameter;
}

MStatus GaussianNode::setDependentsDirty(const MPlug& plug, MPlugArray& plugArray) {
    if (plug == aFilePath) {
        MGlobal::displayInfo("[GaussianSplat] filePath attribute changed, setting dirty.");
        dirty = true;
        MHWRender::MRenderer::setGeometryDrawDirty(thisMObject());
    }
    return MPxNode::setDependentsDirty(plug, plugArray);
}

MBoundingBox GaussianNode::boundingBox() const {
    if (splatData.splatCount == 0) {
        // Return a visible box initially so Maya calls draw
        return MBoundingBox(MPoint(-10, -10, -10), MPoint(10, 10, 10));
    }

    const float* mn = splatData.boundsMin;
    const float* mx = splatData.boundsMax;
    return MBoundingBox(MPoint(mn[0], mn[1], mn[2]), MPoint(mx[0], mx[1], mx[2]));
}
