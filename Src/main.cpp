/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * Licensed under the Oculus SDK License Agreement (the "License");
 * you may not use the Oculus SDK except in compliance with the License,
 * which is provided at the time of installation or download, or which
 * otherwise accompanies this software in either electronic or hard copy form.
 *
 * You may obtain a copy of the License at
 * https://developer.oculus.com/licenses/oculussdk/
 *
 * Unless required by applicable law or agreed to in writing, the Oculus SDK
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
/*******************************************************************************

Filename    :   Main.cpp
Content     :   Simple test app to test openxr hands
Created     :   Sept 2020
Authors     :   Federico Schliemann
Language    :   C++
Copyright:  Copyright (c) Facebook Technologies, LLC and its affiliates. All rights reserved.

*******************************************************************************/

#include <cstdint>
#include <cstdio>
#include <sys/stat.h>
#include <cerrno>
#include <cstring>
#include <array>
#include <algorithm>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <random>
#include <vector>
#include <android/log.h>
#include "HandRecorder.h"
#include "HandGestureFeatures.h"
#include "GestureAlgorithms.h"

#include "XrApp.h"

#include "Input/SkeletonRenderer.h"
#include "Input/ControllerRenderer.h"
#include "Input/TinyUI.h"
#include "Input/AxisRenderer.h"
#include "Input/HandRenderer.h"
#include "Render/SimpleBeamRenderer.h"
#include "Render/GeometryRenderer.h"

#define FORCE_ONLY_SIMPLE_CONTROLLER_PROFILE

class XrHandsApp : public OVRFW::XrApp {
   public:
    XrHandsApp() : OVRFW::XrApp() {
        BackgroundColor = OVR::Vector4f(0.60f, 0.95f, 0.4f, 1.0f);
    }

    // Returns a list of OpenXr extensions needed for this app
    virtual std::vector<const char*> GetExtensions() override {
        std::vector<const char*> extensions = XrApp::GetExtensions();
        extensions.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
        extensions.push_back(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME);
        extensions.push_back(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
        extensions.push_back(XR_FB_HAND_TRACKING_CAPSULES_EXTENSION_NAME);
        return extensions;
    }

#ifdef FORCE_ONLY_SIMPLE_CONTROLLER_PROFILE
    // Returns a map from interaction profile paths to vectors of suggested bindings.
    // xrSuggestInteractionProfileBindings() is called once for each interaction profile path in the
    // returned map.
    // Apps are encouraged to suggest bindings for every device/interaction profile they support.
    // Override this for custom action bindings, or modify the default bindings.
    std::unordered_map<XrPath, std::vector<XrActionSuggestedBinding>> GetSuggestedBindings(
        XrInstance instance) override {
        // Get base suggested bindings
        std::unordered_map<XrPath, std::vector<XrActionSuggestedBinding>> allSuggestedBindings =
            XrApp::GetSuggestedBindings(instance);

        std::unordered_map<XrPath, std::vector<XrActionSuggestedBinding>>
            onlySimpleSuggestedBindings{};

        XrPath simpleInteractionProfile = XR_NULL_PATH;
        OXR(xrStringToPath(
            instance, "/interaction_profiles/khr/simple_controller", &simpleInteractionProfile));

        // Only copy over suggested bindings for the simple interaction profile
        onlySimpleSuggestedBindings[simpleInteractionProfile] =
            allSuggestedBindings[simpleInteractionProfile];

        return onlySimpleSuggestedBindings;
    }
#endif

    // Must return true if the application initializes successfully.
    virtual bool AppInit(const xrJava* context) override {
        if (false == ui_.Init(context, GetFileSys())) {
            ALOG("TinyUI::Init FAILED.");
            return false;
        }
        __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "Recorder v2 initialized");
        std::vector<uint8_t> fontData;
        const bool fontPresent = GetFileSys()->ReadFile("apk://localhost/res/raw/efigs.fnt", fontData);
        __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "Bundled font readable=%d bytes=%zu",
                            fontPresent, fontData.size());
        // Private app storage: export from a debug build using ADB run-as.
        JNIEnv* env = context->Env;
        env->GetJavaVM(&javaVm_);
        modelActivity_ = env->NewGlobalRef(context->ActivityObject);
        jclass modelActivityClass = env->GetObjectClass(context->ActivityObject);
        loadModelMethod_ = env->GetMethodID(modelActivityClass, "loadGestureModel", "()Ljava/lang/String;");
        predictModelMethod_ = env->GetMethodID(modelActivityClass, "predictGesture", "([F)I");
        bool modelLoaded = false;
        if (loadModelMethod_ && predictModelMethod_) {
            auto loadError = static_cast<jstring>(env->CallObjectMethod(context->ActivityObject, loadModelMethod_));
            if (!env->ExceptionCheck() && loadError) {
                const char* message = env->GetStringUTFChars(loadError, nullptr);
                modelLoaded = message && message[0] == '\0';
                if (!modelLoaded) __android_log_print(ANDROID_LOG_ERROR, "HandGestureModel", "Model load failed: %s", message ? message : "unknown error");
                if (message) env->ReleaseStringUTFChars(loadError, message);
                env->DeleteLocalRef(loadError);
            }
        }
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        modelReady_ = modelLoaded;
        inferenceEnabled_[3] = modelReady_;
        __android_log_print(modelReady_ ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR,
                            "HandGestureModel", "Lite model %s", modelReady_ ? "loaded" : "unavailable");
        env->DeleteLocalRef(modelActivityClass);
        jclass activityClass = env->GetObjectClass(context->ActivityObject);
        jmethodID getFiles = env->GetMethodID(activityClass, "getFilesDir",
                                              "()Ljava/io/File;");
        jobject files = env->CallObjectMethod(context->ActivityObject, getFiles);
        if (files && !env->ExceptionCheck()) {
            jclass fileClass = env->GetObjectClass(files);
            jmethodID getPath = env->GetMethodID(fileClass, "getAbsolutePath", "()Ljava/lang/String;");
            auto path = static_cast<jstring>(env->CallObjectMethod(files, getPath));
            if (path && !env->ExceptionCheck()) {
                const char* utf = env->GetStringUTFChars(path, nullptr);
                if (utf) {
                    recordingDirectory_ = std::string(utf) + "/recordings";
                    env->ReleaseStringUTFChars(path, utf);
                    if (mkdir(recordingDirectory_.c_str(), 0700) != 0 && errno != EEXIST)
                        recordingDirectory_.clear();
                }
                env->DeleteLocalRef(path);
            }
            env->DeleteLocalRef(fileClass);
        }
        if (files) env->DeleteLocalRef(files);
        env->DeleteLocalRef(activityClass);
        if (env->ExceptionCheck()) { env->ExceptionClear(); recordingDirectory_.clear(); }

        __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "Recording directory: %s",
                            recordingDirectory_.empty() ? "UNAVAILABLE" : recordingDirectory_.c_str());
        ui_.SetUnhandledClickHandler([]() {
            __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "Pinch detected outside a button; aim then pinch");
        });
        statusLabel_ = ui_.AddLabel("READY - pinch START to record", {0, 0.65f, -1.5f}, {850, 100});
        InitializeDebugUi();
        InitializeGestureTestUi();
        if (!modelReady_) SetDebugOutput(3, "N/A (model unavailable)", -1.0);
        ui_.AddButton("START", {-0.30f, 0.40f, -1.5f}, {250, 120}, [this]() {
            __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "START clicked");
            if (!recorder_.Running()) {
                if (recordingDirectory_.empty() || !recorder_.Start(recordingDirectory_)) {
                    const int errorNumber = errno;
                    __android_log_print(ANDROID_LOG_ERROR, "HandRecorder",
                        "START FAILED directory=%s file=%s errno=%d (%s)",
                        recordingDirectory_.c_str(), recorder_.Path().c_str(),
                        errorNumber, strerror(errorNumber));
                    statusLabel_->SetText("ERROR - cannot open recording file");
                    statusLabel_->SetSurfaceColor(0, {1, 0.5f, 0, 1});
                } else {
                    statusLabel_->SetText("RECORDING - pinch STOP to save");
                    statusLabel_->SetSurfaceColor(0, {1, 0, 0, 1});
                    __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "Recording to %s", recorder_.Path().c_str());
                }
            }
        });
        ui_.AddButton("STOP / SAVE", {0.30f, 0.40f, -1.5f}, {250, 120}, [this]() {
            __android_log_print(ANDROID_LOG_INFO, "HandRecorder", "STOP clicked");
            StopRecording();
        });
        ui_.AddLabel("26 joints per hand / LOCAL space / timestamped CSV",
                     {0, 0.15f, -1.5f}, {950, 90});
        statusLabel_->SetSurfaceColor(0, {0, 0.3f, 1, 1});

        // Inspect hand tracking system properties
        XrSystemHandTrackingPropertiesEXT handTrackingSystemProperties{
            XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
        XrSystemProperties systemProperties{
            XR_TYPE_SYSTEM_PROPERTIES, &handTrackingSystemProperties};
        OXR(xrGetSystemProperties(GetInstance(), GetSystemId(), &systemProperties));
        if (!handTrackingSystemProperties.supportsHandTracking) {
            // The system does not support hand tracking
            ALOG("xrGetSystemProperties XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT FAILED.");
            return false;
        } else {
            ALOG(
                "xrGetSystemProperties XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT OK - initiallizing hand tracking...");
        }

        /// Hook up extensions for hand tracking
        OXR(xrGetInstanceProcAddr(
            GetInstance(),
            "xrCreateHandTrackerEXT",
            (PFN_xrVoidFunction*)(&xrCreateHandTrackerEXT_)));
        OXR(xrGetInstanceProcAddr(
            GetInstance(),
            "xrDestroyHandTrackerEXT",
            (PFN_xrVoidFunction*)(&xrDestroyHandTrackerEXT_)));
        OXR(xrGetInstanceProcAddr(
            GetInstance(),
            "xrLocateHandJointsEXT",
            (PFN_xrVoidFunction*)(&xrLocateHandJointsEXT_)));

        /// Hook up extensions for hand rendering
        OXR(xrGetInstanceProcAddr(
            GetInstance(), "xrGetHandMeshFB", (PFN_xrVoidFunction*)(&xrGetHandMeshFB_)));

        return true;
    }

    void StopRecording() {
        const bool hadFile = !recorder_.Path().empty();
        const bool wasRunning = recorder_.Running();
        recorder_.Stop();
        if (wasRunning || recorder_.Error()) {
            __android_log_print(recorder_.Error() ? ANDROID_LOG_ERROR : ANDROID_LOG_INFO,
                "HandRecorder", "Recording %s: %s", recorder_.Error() ? "INCOMPLETE" : "saved",
                recorder_.Path().c_str());
        }
        if (statusLabel_) {
            statusLabel_->SetText(recorder_.Error() ? "ERROR - recording incomplete; check storage" :
                                  hadFile ? "SAVED - pinch START for a new recording" : "READY");
            statusLabel_->SetSurfaceColor(0, recorder_.Error() ? OVR::Vector4f(1, 0.5f, 0, 1) :
                                                               OVR::Vector4f(0, 0.3f, 1, 1));
        }
    }
    void AppLostFocus() override {
        StopRecording();
        FinishGestureTest("INTERRUPTED");
    }
    void AppPaused(const xrJava* context) override {
        StopRecording();
        FinishGestureTest("INTERRUPTED");
    }

    virtual void AppShutdown(const xrJava* context) override {
        StopRecording();
        FinishGestureTest("INTERRUPTED");
        if (modelActivity_ && context && context->Env) { context->Env->DeleteGlobalRef(modelActivity_); modelActivity_ = nullptr; }
        modelReady_ = false;
        /// unhook extensions for hand tracking
        xrCreateHandTrackerEXT_ = nullptr;
        xrDestroyHandTrackerEXT_ = nullptr;
        xrLocateHandJointsEXT_ = nullptr;
        xrGetHandMeshFB_ = nullptr;

        OVRFW::XrApp::AppShutdown(context);
        ui_.Shutdown();
    }

    virtual bool SessionInit() override {

        /// Use LocalSpace instead of Stage Space.
        CurrentSpace = LocalSpace;

        /// Init session bound objects
        if (false == controllerRenderL_.Init(true)) {
            ALOG("AppInit::Init L controller renderer FAILED.");
            return false;
        }
        if (false == controllerRenderR_.Init(false)) {
            ALOG("AppInit::Init R controller renderer FAILED.");
            return false;
        }
        beamRenderer_.Init(GetFileSys(), nullptr, OVR::Vector4f(1.0f), 1.0f);

        /// Hand rendering
        axisRendererL_.Init();
        axisRendererR_.Init();

        /// Hand Trackers
        if (xrCreateHandTrackerEXT_) {
            XrHandTrackerCreateInfoEXT createInfo{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
            createInfo.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
            createInfo.hand = XR_HAND_LEFT_EXT;
            OXR(xrCreateHandTrackerEXT_(GetSession(), &createInfo, &handTrackerL_));
            createInfo.hand = XR_HAND_RIGHT_EXT;
            OXR(xrCreateHandTrackerEXT_(GetSession(), &createInfo, &handTrackerR_));

            ALOG("xrCreateHandTrackerEXT handTrackerL_=%llx", (long long)handTrackerL_);
            ALOG("xrCreateHandTrackerEXT handTrackerR_=%llx", (long long)handTrackerR_);

            /// Setup skinning meshes for both hands
            if (xrGetHandMeshFB_) {
                for (int handIndex = 0; handIndex < 2; ++handIndex) {
                    /// Alias everything for initialization
                    const bool isLeft = (handIndex == 0);
                    auto& handTracker = isLeft ? handTrackerL_ : handTrackerR_;
                    auto& handRenderer = isLeft ? handRendererL_ : handRendererR_;
                    auto& handJointRenderers = isLeft ? handJointRenderersL_ : handJointRenderersR_;
                    auto* jointLocations = isLeft ? jointLocationsL_ : jointLocationsR_;
                    auto& handCapsuleRenderers =
                        isLeft ? handCapsuleRenderersL_ : handCapsuleRenderersR_;

                    /// two-call pattern for mesh data
                    /// call 1 - figure out sizes

                    /// mesh
                    XrHandTrackingMeshFB mesh{XR_TYPE_HAND_TRACKING_MESH_FB};
                    mesh.next = nullptr;
                    /// mesh - skeleton
                    mesh.jointCapacityInput = 0;
                    mesh.jointCountOutput = 0;
                    mesh.jointBindPoses = nullptr;
                    mesh.jointRadii = nullptr;
                    mesh.jointParents = nullptr;
                    /// mesh - vertex
                    mesh.vertexCapacityInput = 0;
                    mesh.vertexCountOutput = 0;
                    mesh.vertexPositions = nullptr;
                    mesh.vertexNormals = nullptr;
                    mesh.vertexUVs = nullptr;
                    mesh.vertexBlendIndices = nullptr;
                    mesh.vertexBlendWeights = nullptr;
                    /// mesh - index
                    mesh.indexCapacityInput = 0;
                    mesh.indexCountOutput = 0;
                    mesh.indices = nullptr;
                    /// get mesh sizes
                    OXR(xrGetHandMeshFB_(handTracker, &mesh));

                    /// mesh storage - update sizes
                    mesh.jointCapacityInput = mesh.jointCountOutput;
                    mesh.vertexCapacityInput = mesh.vertexCountOutput;
                    mesh.indexCapacityInput = mesh.indexCountOutput;
                    /// skeleton
                    std::vector<XrPosef> jointBindLocations;
                    std::vector<XrHandJointEXT> parentData;
                    std::vector<float> jointRadii;
                    jointBindLocations.resize(mesh.jointCountOutput);
                    parentData.resize(mesh.jointCountOutput);
                    jointRadii.resize(mesh.jointCountOutput);
                    mesh.jointBindPoses = jointBindLocations.data();
                    mesh.jointParents = parentData.data();
                    mesh.jointRadii = jointRadii.data();
                    /// vertex
                    std::vector<XrVector3f> vertexPositions;
                    std::vector<XrVector3f> vertexNormals;
                    std::vector<XrVector2f> vertexUVs;
                    std::vector<XrVector4sFB> vertexBlendIndices;
                    std::vector<XrVector4f> vertexBlendWeights;
                    vertexPositions.resize(mesh.vertexCountOutput);
                    vertexNormals.resize(mesh.vertexCountOutput);
                    vertexUVs.resize(mesh.vertexCountOutput);
                    vertexBlendIndices.resize(mesh.vertexCountOutput);
                    vertexBlendWeights.resize(mesh.vertexCountOutput);
                    mesh.vertexPositions = vertexPositions.data();
                    mesh.vertexNormals = vertexNormals.data();
                    mesh.vertexUVs = vertexUVs.data();
                    mesh.vertexBlendIndices = vertexBlendIndices.data();
                    mesh.vertexBlendWeights = vertexBlendWeights.data();
                    /// index
                    std::vector<int16_t> indices;
                    indices.resize(mesh.indexCountOutput);
                    mesh.indices = indices.data();

                    /// call 2 - fill in the data
                    /// chain capsules
                    XrHandTrackingCapsulesStateFB capsuleState{
                        XR_TYPE_HAND_TRACKING_CAPSULES_STATE_FB};
                    capsuleState.next = nullptr;
                    mesh.next = &capsuleState;

                    /// get mesh data
                    OXR(xrGetHandMeshFB_(handTracker, &mesh));
                    /// init renderer
                    handRenderer.Init(&mesh, true);
                    /// Render jointRadius for all left hand joints
                    {
                        handJointRenderers.resize(XR_HAND_JOINT_COUNT_EXT);
                        for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                            const OVR::Posef pose = FromXrPosef(jointLocations[i].pose);
                            OVRFW::GeometryRenderer& gr = handJointRenderers[i];
                            gr.Init(OVRFW::BuildTesselatedCapsuleDescriptor(
                                mesh.jointRadii[i], 0.0f, 7, 7));
                            gr.SetPose(pose);
                            gr.DiffuseColor = jointColor_;
                        }
                    }
                    /// One time init for capsules
                    {
                        handCapsuleRenderers.resize(XR_FB_HAND_TRACKING_CAPSULE_COUNT);
                        for (int i = 0; i < XR_FB_HAND_TRACKING_CAPSULE_COUNT; ++i) {
                            const OVR::Vector3f p0 =
                                FromXrVector3f(capsuleState.capsules[i].points[0]);
                            const OVR::Vector3f p1 =
                                FromXrVector3f(capsuleState.capsules[i].points[1]);
                            const OVR::Vector3f d = (p1 - p0);
                            const float h = d.Length();
                            const float r = capsuleState.capsules[i].radius;
                            const OVR::Quatf look = OVR::Quatf::LookRotation(d, {0, 1, 0});
                            OVRFW::GeometryRenderer& gr = handCapsuleRenderers[i];
                            gr.Init(OVRFW::BuildTesselatedCapsuleDescriptor(r, h, 7, 7));
                            gr.SetPose(OVR::Posef(look, p0));
                            gr.DiffuseColor = capsuleColor_;
                        }
                    }
                    /// Print hierarchy
                    {
                        for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                            const OVR::Posef pose = FromXrPosef(jointLocations[i].pose);
                            ALOG(
                                " { {%.6f, %.6f, %.6f},  {%.6f, %.6f, %.6f, %.6f} } // joint = %d, parent = %d",
                                pose.Translation.x,
                                pose.Translation.y,
                                pose.Translation.z,
                                pose.Rotation.x,
                                pose.Rotation.y,
                                pose.Rotation.z,
                                pose.Rotation.w,
                                i,
                                (int)parentData[i]);
                        }
                    }
                }
            }
        }

        return true;
    }

    virtual void SessionEnd() override {
        StopRecording();
        /// Hand Tracker
        if (xrDestroyHandTrackerEXT_) {
            OXR(xrDestroyHandTrackerEXT_(handTrackerL_));
            OXR(xrDestroyHandTrackerEXT_(handTrackerR_));
        }
        controllerRenderL_.Shutdown();
        controllerRenderR_.Shutdown();
        beamRenderer_.Shutdown();
        axisRendererL_.Shutdown();
        axisRendererR_.Shutdown();
        handRendererL_.Shutdown();
        handRendererR_.Shutdown();
    }

    // Update state
    virtual void Update(const OVRFW::ovrApplFrameIn& in) override {
        ui_.HitTestDevices().clear();

        if ((in.AllButtons & OVRFW::ovrApplFrameIn::kButtonY) != 0) {
            ALOG("Y button is pressed!");
        }
        if ((in.AllButtons & OVRFW::ovrApplFrameIn::kButtonMenu) != 0) {
            ALOG("Menu button is pressed!");
        }
        if ((in.AllButtons & OVRFW::ovrApplFrameIn::kButtonA) != 0) {
            ALOG("A button is pressed!");
        }
        if ((in.AllButtons & OVRFW::ovrApplFrameIn::kButtonB) != 0) {
            ALOG("B button is pressed!");
        }
        if ((in.AllButtons & OVRFW::ovrApplFrameIn::kButtonX) != 0) {
            ALOG("X button is pressed!");
        }

        /// Hands
        if (xrLocateHandJointsEXT_) {
            /// L
            XrHandTrackingScaleFB scaleL{XR_TYPE_HAND_TRACKING_SCALE_FB};
            scaleL.next = nullptr;
            scaleL.sensorOutput = 1.0f;
            scaleL.currentOutput = 1.0f;
            scaleL.overrideValueInput = 1.00f;
            scaleL.overrideHandScale = XR_FALSE; // XR_TRUE;
            XrHandTrackingCapsulesStateFB capsuleStateL{XR_TYPE_HAND_TRACKING_CAPSULES_STATE_FB};
            capsuleStateL.next = &scaleL;
            XrHandTrackingAimStateFB aimStateL{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
            aimStateL.next = &capsuleStateL;
            XrHandJointVelocitiesEXT velocitiesL{XR_TYPE_HAND_JOINT_VELOCITIES_EXT};
            velocitiesL.next = &aimStateL;
            velocitiesL.jointCount = XR_HAND_JOINT_COUNT_EXT;
            velocitiesL.jointVelocities = jointVelocitiesL_;
            XrHandJointLocationsEXT locationsL{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
            locationsL.next = &velocitiesL;
            locationsL.jointCount = XR_HAND_JOINT_COUNT_EXT;
            locationsL.jointLocations = jointLocationsL_;
            /// R
            XrHandTrackingScaleFB scaleR{XR_TYPE_HAND_TRACKING_SCALE_FB};
            scaleR.next = nullptr;
            scaleR.sensorOutput = 1.0f;
            scaleR.currentOutput = 1.0f;
            scaleR.overrideValueInput = 1.00f;
            scaleR.overrideHandScale = XR_FALSE; // XR_TRUE;
            XrHandTrackingCapsulesStateFB capsuleStateR{XR_TYPE_HAND_TRACKING_CAPSULES_STATE_FB};
            capsuleStateR.next = &scaleR;
            XrHandTrackingAimStateFB aimStateR{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
            aimStateR.next = &capsuleStateR;
            XrHandJointVelocitiesEXT velocitiesR{XR_TYPE_HAND_JOINT_VELOCITIES_EXT};
            velocitiesR.next = &aimStateR;
            velocitiesR.jointCount = XR_HAND_JOINT_COUNT_EXT;
            velocitiesR.jointVelocities = jointVelocitiesR_;
            XrHandJointLocationsEXT locationsR{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
            locationsR.next = &velocitiesR;
            locationsR.jointCount = XR_HAND_JOINT_COUNT_EXT;
            locationsR.jointLocations = jointLocationsR_;

            XrHandJointsLocateInfoEXT locateInfoL{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
            locateInfoL.baseSpace = GetLocalSpace();
            locateInfoL.time = ToXrTime(in.PredictedDisplayTime);
            if (XR_FAILED(xrLocateHandJointsEXT_(handTrackerL_, &locateInfoL, &locationsL)))
                locationsL.isActive = XR_FALSE;

            XrHandJointsLocateInfoEXT locateInfoR{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
            locateInfoR.baseSpace = GetLocalSpace();
            locateInfoR.time = ToXrTime(in.PredictedDisplayTime);
            if (XR_FAILED(xrLocateHandJointsEXT_(handTrackerR_, &locateInfoR, &locationsR)))
                locationsR.isActive = XR_FALSE;
            recorder_.Capture(locateInfoL.time, locationsL, locationsR);
            RunGestureInference(locationsL, locationsR);
            UpdateGestureTestUi();
            if (recorder_.Error()) StopRecording();

            std::vector<OVR::Posef> handJointsL;
            std::vector<OVR::Posef> handJointsR;

            // Determine which joints are actually tracked
            // XrSpaceLocationFlags isTracked = XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT
            //    | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;

            // Tracked joints and computed joints can all be valid
            XrSpaceLocationFlags isValid =
                XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;

            handTrackedL_ = false;
            handTrackedR_ = false;

            if (locationsL.isActive) {
                for (int i = 0; i < XR_FB_HAND_TRACKING_CAPSULE_COUNT; ++i) {
                    const OVR::Vector3f p0 = FromXrVector3f(capsuleStateL.capsules[i].points[0]);
                    const OVR::Vector3f p1 = FromXrVector3f(capsuleStateL.capsules[i].points[1]);
                    const OVR::Vector3f d = (p1 - p0);
                    const OVR::Quatf look = OVR::Quatf::LookRotation(d, {0, 1, 0});
                    /// apply inverse scale here
                    const float h = d.Length() / scaleL.currentOutput;
                    const OVR::Vector3f start = p0 + look.Rotate(OVR::Vector3f(0, 0, -h / 2));
                    OVRFW::GeometryRenderer& gr = handCapsuleRenderersL_[i];
                    gr.SetScale(OVR::Vector3f(scaleL.currentOutput));
                    gr.SetPose(OVR::Posef(look, start));
                    gr.Update();
                }
                for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                    if ((jointLocationsL_[i].locationFlags & isValid) == isValid) {
                        const auto p = FromXrPosef(jointLocationsL_[i].pose);
                        handJointsL.push_back(p);
                        handTrackedL_ = true;
                        OVRFW::GeometryRenderer& gr = handJointRenderersL_[i];
                        gr.SetScale(OVR::Vector3f(scaleL.currentOutput));
                        gr.SetPose(p);
                        gr.Update();
                    }
                }
                handRendererL_.Update(&jointLocationsL_[0]);
                const bool didPinch =
                    (aimStateL.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;
                if ((aimStateL.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB) != 0 &&
                    (aimStateL.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) == 0) {
                    ui_.AddHitTestRay(FromXrPosef(aimStateL.aimPose), didPinch, 0);
                }
            }
            if (locationsR.isActive) {
                for (int i = 0; i < XR_FB_HAND_TRACKING_CAPSULE_COUNT; ++i) {
                    const OVR::Vector3f p0 = FromXrVector3f(capsuleStateR.capsules[i].points[0]);
                    const OVR::Vector3f p1 = FromXrVector3f(capsuleStateR.capsules[i].points[1]);
                    const OVR::Vector3f d = (p1 - p0);
                    const OVR::Quatf look = OVR::Quatf::LookRotation(d, {0, 1, 0});
                    /// apply inverse scale here
                    const float h = d.Length() / scaleR.currentOutput;
                    const OVR::Vector3f start = p0 + look.Rotate(OVR::Vector3f(0, 0, -h / 2));
                    OVRFW::GeometryRenderer& gr = handCapsuleRenderersR_[i];
                    gr.SetScale(OVR::Vector3f(scaleR.currentOutput));
                    gr.SetPose(OVR::Posef(look, start));
                    gr.Update();
                }
                for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                    if ((jointLocationsR_[i].locationFlags & isValid) == isValid) {
                        const auto p = FromXrPosef(jointLocationsR_[i].pose);
                        handJointsR.push_back(p);
                        handTrackedR_ = true;
                        OVRFW::GeometryRenderer& gr = handJointRenderersR_[i];
                        gr.SetScale(OVR::Vector3f(scaleR.currentOutput));
                        gr.SetPose(p);
                        gr.Update();
                    }
                }
                handRendererR_.Update(&jointLocationsR_[0]);
                const bool didPinch =
                    (aimStateR.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0;

                if ((aimStateR.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB) != 0 &&
                    (aimStateR.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) == 0) {
                    ui_.AddHitTestRay(FromXrPosef(aimStateR.aimPose), didPinch, 1);
                }
            }
            axisRendererL_.Update(handJointsL);
            axisRendererR_.Update(handJointsR);
        }

        if (in.LeftRemoteTracked && !handTrackedL_) {
            controllerRenderL_.Update(in.LeftRemotePose);
            const bool didPinch = in.LeftRemoteIndexTrigger > 0.5f;
            ui_.AddHitTestRay(in.LeftRemotePointPose, didPinch, 2);
        }
        if (in.RightRemoteTracked && !handTrackedR_) {
            controllerRenderR_.Update(in.RightRemotePose);
            const bool didPinch = in.RightRemoteIndexTrigger > 0.5f;
            ui_.AddHitTestRay(in.RightRemotePointPose, didPinch, 3);
        }

        UpdateDebugUiPoses(in.HeadPose);
        if (!settingsAnchored_) {
            AnchorSettingsPanel(in.HeadPose);
            settingsAnchored_ = true;
        }
        ui_.Update(in);
        beamRenderer_.Update(in, ui_.HitTestDevices());
    }

    // Render eye buffers while running
    virtual void Render(const OVRFW::ovrApplFrameIn& in, OVRFW::ovrRendererOutput& out) override {
        /// Render UI
        ui_.Render(in, out);

        /// Render controllers when hands are not tracked
        if (in.LeftRemoteTracked && !handTrackedL_) {
            controllerRenderL_.Render(out.Surfaces);
        }
        if (in.RightRemoteTracked && !handTrackedR_) {
            controllerRenderR_.Render(out.Surfaces);
        }

        /// Render hand axes
        if (handTrackedL_) {
            axisRendererL_.Render(OVR::Matrix4f(), in, out);

            if (renderJointsL_) {
                for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                    OVRFW::GeometryRenderer& gr = handJointRenderersL_[i];
                    const auto flags = jointLocationsL_[i].locationFlags;
                    const auto required = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                    if ((flags & required) == required) gr.Render(out.Surfaces);
                }
            }

            if (renderCapsulesL_) {
                for (int i = 0; i < XR_FB_HAND_TRACKING_CAPSULE_COUNT; ++i) {
                    OVRFW::GeometryRenderer& gr = handCapsuleRenderersL_[i];
                    gr.Render(out.Surfaces);
                }
            }

            if (renderMeshL_) {
                handRendererL_.Render(out.Surfaces);
            }
        }
        if (handTrackedR_) {
            axisRendererR_.Render(OVR::Matrix4f(), in, out);

            if (renderJointsR_) {
                for (int i = 0; i < XR_HAND_JOINT_COUNT_EXT; ++i) {
                    OVRFW::GeometryRenderer& gr = handJointRenderersR_[i];
                    const auto flags = jointLocationsR_[i].locationFlags;
                    const auto required = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                    if ((flags & required) == required) gr.Render(out.Surfaces);
                }
            }

            if (renderCapsulesR_) {
                for (int i = 0; i < XR_FB_HAND_TRACKING_CAPSULE_COUNT; ++i) {
                    OVRFW::GeometryRenderer& gr = handCapsuleRenderersR_[i];
                    gr.Render(out.Surfaces);
                }
            }

            if (renderMeshR_) {
                handRendererR_.Render(out.Surfaces);
            }
        }

        /// Render beams
        beamRenderer_.Render(in, out);
    }

    void RunGestureInference(const XrHandJointLocationsEXT& left,
                             const XrHandJointLocationsEXT& right) {
        bool anyEnabled = false;
        for (bool enabled : inferenceEnabled_) anyEnabled = anyEnabled || enabled;
        if (!anyEnabled) return;
        std::array<float, 30> features{};
        if (!HandGesture::ExtractFeatures(left, right, features)) {
            if (!trackingInvalid_) {
                __android_log_print(ANDROID_LOG_INFO, "HandGestureModel", "Prediction unavailable: invalid hand joints");
            }
            for (int i = 0; i < kDebugMethodCount; ++i)
                if (inferenceEnabled_[i]) {
                    SetDebugOutput(i, "N/A (tracking)", -1.0);
                }
            trackingInvalid_ = true;
            strictRuleState_.Reset();
            companionRuleState_.Reset();
            hasLastInferenceFrame_ = false;
            if (testRunning_) {
                ++testInvalidTrackingFrames_;
                testCandidate_ = -2;
                testNeutralStart_ = {};
                testPoseDepartedNeutral_ = false;
                testGesturePeakAngleDelta_ = 0.0f;
            }
            return;
        }
        trackingInvalid_ = false;
        const auto frameTime = std::chrono::steady_clock::now();
        const double gapSeconds = hasLastInferenceFrame_ ?
            std::chrono::duration<double>(frameTime - lastInferenceFrame_).count() : 0.0;
        if (hasLastInferenceFrame_ && gapSeconds > 0.1) {
            for (int i = 0; i < kDebugMethodCount; ++i)
                if (inferenceEnabled_[i]) ++lossFrames_[i];
        }
        lastInferenceFrame_ = frameTime;
        hasLastInferenceFrame_ = true;

        const auto recordPrediction = [this](int index, int prediction, double elapsedMs) {
            std::string result;
            if (prediction >= 0 && prediction < 11) {
                static const char* classes[] = {"left_index", "left_little", "left_middle", "left_ring",
                    "left_thumb", "neutral", "right_index", "right_little", "right_middle",
                    "right_ring", "right_thumb"};
                static const char* digits[] = {"1", "4", "2", "3", "5", "-", "6", "9", "7", "8", "0"};
                result = prediction == 5 ? "neutral" :
                    (std::string(classes[prediction]) + " / digit " + digits[prediction]);
                if (prediction != lastPredictions_[index])
                    __android_log_print(ANDROID_LOG_INFO, "HandGestureModel", "%s prediction=%s digit=%s inference_ms=%.3f",
                        DebugMethodName(index), classes[prediction], digits[prediction], elapsedMs);
            } else if (prediction == -2) {
                result = "reject";
            } else {
                result = "N/A (inference error)";
            }
            if (prediction != lastPredictions_[index]) lastPredictions_[index] = prediction;
            if (elapsedMs >= 0.0) {
                inferenceSamples_[index].push_back(elapsedMs);
                if (inferenceSamples_[index].size() > kInferenceSampleWindow)
                    inferenceSamples_[index].erase(inferenceSamples_[index].begin());
            }
            SetDebugOutput(index, result, elapsedMs);
            ++inferenceCounts_[index];
            inferenceTotalMs_[index] += elapsedMs;
            if (inferenceCounts_[index] >= 120) {
                __android_log_print(ANDROID_LOG_INFO, "HandGestureModel",
                    "%s mean inference time over %d frames: %.3f ms", DebugMethodName(index),
                    inferenceCounts_[index], inferenceTotalMs_[index] / inferenceCounts_[index]);
                inferenceCounts_[index] = 0;
                inferenceTotalMs_[index] = 0.0;
            }
        };
        const auto runNative = [&](int index, auto&& predict) {
            if (!inferenceEnabled_[index]) return;
            const auto start = std::chrono::steady_clock::now();
            const int prediction = predict();
            const double elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            recordPrediction(index, prediction, elapsedMs);
        };

        runNative(0, [&]() { return HeadsetAlgorithms::PredictStrict(features.data(), strictRuleState_, gapSeconds); });
        runNative(1, [&]() { return HeadsetAlgorithms::PredictCompanion(features.data(), companionRuleState_, gapSeconds); });
        runNative(2, [&]() { return HeadsetAlgorithms::PredictNaive(features.data()); });

        if (inferenceEnabled_[3]) {
            if (!modelReady_) {
                SetDebugOutput(3, "N/A (model unavailable)", -1.0);
            } else {
                int prediction = -1;
                double elapsedMs = 0.0;
                if (TryPredictLite(features, prediction, elapsedMs))
                    recordPrediction(3, prediction, elapsedMs);
                else {
                    lastPredictions_[3] = -1;
                    SetDebugOutput(3, "N/A (inference error)", -1.0);
                }
            }
        }

        runNative(4, [&]() { return HeadsetAlgorithms::PredictSvm(features.data()); });
        runNative(5, [&]() { return HeadsetAlgorithms::PredictForest(features.data()); });
        runNative(6, [&]() { return HeadsetAlgorithms::PredictKnn(features.data()); });
        if (testRunning_ && inferenceEnabled_[3])
            HandleGestureTestPrediction(lastPredictions_[3], features);
    }

    bool TryPredictLite(const std::array<float, 30>& features, int& prediction, double& elapsedMs) {
        JNIEnv* env = nullptr;
        bool attached = false;
        if (!javaVm_ || javaVm_->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (!javaVm_ || javaVm_->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
            attached = true;
        }
        jfloatArray input = env->NewFloatArray(static_cast<jsize>(features.size()));
        if (!input) {
            if (attached) javaVm_->DetachCurrentThread();
            return false;
        }
        env->SetFloatArrayRegion(input, 0, static_cast<jsize>(features.size()), features.data());
        const auto start = std::chrono::steady_clock::now();
        const jint output = env->CallIntMethod(modelActivity_, predictModelMethod_, input);
        elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        env->DeleteLocalRef(input);
        const bool failed = env->ExceptionCheck();
        if (failed) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (attached) javaVm_->DetachCurrentThread();
        if (failed || output < 0 || output >= 11) return false;
        prediction = output;
        return true;
    }

   public:
    /// Hands - extension functions
    PFN_xrCreateHandTrackerEXT xrCreateHandTrackerEXT_ = nullptr;
    PFN_xrDestroyHandTrackerEXT xrDestroyHandTrackerEXT_ = nullptr;
    PFN_xrLocateHandJointsEXT xrLocateHandJointsEXT_ = nullptr;
    /// Hands - FB mesh rendering extensions
    PFN_xrGetHandMeshFB xrGetHandMeshFB_ = nullptr;
    /// Hands - tracker handles
    XrHandTrackerEXT handTrackerL_ = XR_NULL_HANDLE;
    XrHandTrackerEXT handTrackerR_ = XR_NULL_HANDLE;
    /// Hands - data buffers
    XrHandJointLocationEXT jointLocationsL_[XR_HAND_JOINT_COUNT_EXT]{};
    XrHandJointLocationEXT jointLocationsR_[XR_HAND_JOINT_COUNT_EXT]{};
    XrHandJointVelocityEXT jointVelocitiesL_[XR_HAND_JOINT_COUNT_EXT]{};
    XrHandJointVelocityEXT jointVelocitiesR_[XR_HAND_JOINT_COUNT_EXT]{};

   private:
    static constexpr int kDebugMethodCount = 7;
    static constexpr size_t kInferenceSampleWindow = 256;
    static constexpr float kGestureTestMinAngleDeltaDegrees = 25.0f;

    static const char* DebugMethodName(int index) {
        static const char* names[kDebugMethodCount] = {
            "Strict", "Comp", "Naive", "LogReg", "RBF SVM", "RF", "kNN"};
        return (index >= 0 && index < kDebugMethodCount) ? names[index] : "Unknown";
    }

    void InitializeDebugUi() {
        settingsBackground_ = ui_.AddLabel("", {-1.12f, 0.12f, -1.2f}, {480, 540});
        SetClickThrough(settingsBackground_);
        settingsTitle_ = ui_.AddLabel("ALGO SETTINGS", {-1.12f, 0.48f, -1.2f}, {230, 60});
        SetClickThrough(settingsTitle_);
        SetMenuFontScale(settingsTitle_, 0.18f);
        for (int i = 0; i < kDebugMethodCount; ++i) {
            const int row = i / 2;
            const int column = i % 2;
            const float boxX = 0.34f + column * 0.44f;
            const float boxY = 0.67f - row * 0.21f;
            debugBoxes_[i] = ui_.AddLabel("", {boxX, boxY, -1.2f}, {190, 80});
            SetClickThrough(debugBoxes_[i]);
            OVRFW::VRMenuFontParms font = debugBoxes_[i]->GetFontParms();
            font.AlignHoriz = OVRFW::HORIZONTAL_LEFT;
            font.AlignVert = OVRFW::VERTICAL_CENTER;
            font.Scale = 0.18f;
            debugBoxes_[i]->SetFontParms(font);
            debugBoxes_[i]->SetTextLocalPosition({-0.175f, 0.0f, 0.0f});
            SetDebugOutput(i, inferenceEnabled_[i] ? "N/A" : "OFF", -1.0);
            const std::string runOn = std::string("RUN ") + std::to_string(i + 1) + " " +
                DebugMethodName(i) + (inferenceEnabled_[i] ? ": ON" : ": OFF");
            algorithmToggles_[i] = ui_.AddButton(runOn,
                {-1.35f + column * 0.47f, 0.12f - row * 0.17f, -1.2f}, {220, 60}, [this, i]() {
                    inferenceEnabled_[i] = !inferenceEnabled_[i];
                    if (i == 3 && !inferenceEnabled_[i] && testRunning_) FinishGestureTest("LR OFF");
                    lastPredictions_[i] = -2;
                    if (!inferenceEnabled_[i]) {
                        SetDebugOutput(i, "OFF", -1.0);
                        if (i == 0) strictRuleState_.Reset();
                        if (i == 1) companionRuleState_.Reset();
                    } else if (i == 3 && !modelReady_) {
                        SetDebugOutput(i, "N/A (model unavailable)", -1.0);
                    } else {
                        SetDebugOutput(i, "N/A", -1.0);
                    }
                    const std::string label = std::string("RUN ") + std::to_string(i + 1) + " " +
                        DebugMethodName(i) + (inferenceEnabled_[i] ? ": ON" : ": OFF");
                    if (algorithmToggles_[i]) algorithmToggles_[i]->SetText(label.c_str());
                    __android_log_print(ANDROID_LOG_INFO, "HandGestureModel", "%s inference %s",
                        DebugMethodName(i), inferenceEnabled_[i] ? "started" : "stopped");
                });
            SetMenuFontScale(algorithmToggles_[i], 0.18f);
        }
    }

    static void SetMenuFontScale(OVRFW::VRMenuObject* object, float scale) {
        if (!object) return;
        OVRFW::VRMenuFontParms font = object->GetFontParms();
        font.Scale = scale;
        object->SetFontParms(font);
    }

    static void SetClickThrough(OVRFW::VRMenuObject* object) {
        if (object) object->AddFlags(OVRFW::VRMenuObjectFlags_t(OVRFW::VRMENUOBJECT_DONT_HIT_ALL));
    }

    void SetDebugOutput(int index, const std::string& result, double inferenceMs) {
        if (index < 0 || index >= kDebugMethodCount || !debugBoxes_[index]) return;
        static const char* shortNames[kDebugMethodCount] = {"Strict", "Comp", "Naive", "LR", "SVM", "RF", "kNN"};
        std::ostringstream timing;
        const auto& samples = inferenceSamples_[index];
        if (samples.empty()) {
            if (inferenceMs >= 0.0)
                timing << std::fixed << std::setprecision(1) << "Avg/P99: " << inferenceMs << "/N/Ams";
            else timing << "Avg/P99: N/A";
        }
        else {
            double sum = 0.0;
            for (double value : samples) sum += value;
            auto sorted = samples;
            std::sort(sorted.begin(), sorted.end());
            const size_t p99Index = static_cast<size_t>(std::ceil(0.99 * sorted.size())) - 1;
            timing << std::fixed << std::setprecision(1) << "Avg/P99: "
                   << (sum / samples.size()) << "/" << sorted[p99Index] << "ms";
        }
        std::ostringstream text;
        text << "ID: " << std::setw(2) << std::setfill('0') << (index + 1) << " " << shortNames[index]
             << " Loss: " << lossFrames_[index] << "\nResult: " << result << "\n" << timing.str();
        const std::string value = text.str();
        if (value != debugBoxText_[index]) {
            debugBoxes_[index]->SetText(value.c_str());
            debugBoxText_[index] = value;
        }
    }

    static int GestureDigit(int prediction) {
        static const int digits[] = {1, 4, 2, 3, 5, -1, 6, 9, 7, 8, 0};
        return prediction >= 0 && prediction < 11 ? digits[prediction] : -1;
    }

    std::string PredictionForCsv(int index) const {
        if (index < 0 || index >= kDebugMethodCount) return "N/A";
        if (!inferenceEnabled_[index]) return "OFF";
        const int prediction = lastPredictions_[index];
        if (prediction == -2) return "REJECT";
        if (prediction < 0) return "N/A";
        if (prediction == 5) return "NEUTRAL";
        return std::to_string(GestureDigit(prediction));
    }

    void InitializeGestureTestUi() {
        testPanel_ = ui_.AddLabel("", {0.0f, -0.70f, -1.2f}, {760, 330});
        SetClickThrough(testPanel_);
        testPanel_->SetSurfaceColor(0, {0.02f, 0.02f, 0.05f, 0.92f});
        SetMenuFontScale(testPanel_, 0.18f);
        for (int i = 0; i < 10; ++i) {
            const float x = -0.675f + 0.15f * i;
            testDigits_[i] = ui_.AddLabel("", {x, -0.39f, -1.2f}, {72, 68});
            SetClickThrough(testDigits_[i]);
            SetMenuFontScale(testDigits_[i], 0.30f);
        }
        testStartButton_ = ui_.AddButton("START", {-0.30f, -0.62f, -1.2f}, {250, 80}, [this]() {
            if (testRunning_) return;
            if (!modelReady_ || !inferenceEnabled_[3]) {
                testStatusText_ = "ENABLE LOGREG FIRST";
                UpdateGestureTestMetrics();
                return;
            }
            if (recordingDirectory_.empty()) {
                testStatusText_ = "CSV STORAGE UNAVAILABLE";
                UpdateGestureTestMetrics();
                return;
            }
            BuildGestureTestSequence();
            testSession_.clear();
            testResponseMs_.clear();
            testAttemptCount_ = testHitCount_ = testStreak_ = testMaxStreak_ = 0;
            testFrameOutputGaps_ = testInvalidTrackingFrames_ = 0;
            testDigitAttempts_.fill(0);
            testDigitHits_.fill(0);
            testTargetIndex_ = 0;
            testRunning_ = true;
            testAwaitNeutral_ = true;
            testNeutralStart_ = {};
            testCompletionPending_ = false;
            testNeutralBaselineValid_ = false;
            testPoseDepartedNeutral_ = false;
            testGesturePeakAngleDelta_ = 0.0f;
            testCandidate_ = -2;
            testFeedbackUntil_ = {};
            testAttemptStart_ = std::chrono::steady_clock::now();
            testSessionStart_ = testAttemptStart_;
            testStatusText_ = "RUNNING";
            UpdateGestureTestDisplay();
            if (testStatus_) testStatus_->SetText("RUNNING SEQ 1/7 · 1/10");
        });
        testStopButton_ = ui_.AddButton("STOP", {0.30f, -0.62f, -1.2f}, {250, 80}, [this]() {
            FinishGestureTest("STOPPED");
        });
        SetMenuFontScale(testStartButton_, 0.22f);
        SetMenuFontScale(testStopButton_, 0.22f);
        testStatus_ = ui_.AddLabel("READY", {0.0f, -0.88f, -1.2f}, {720, 70});
        SetClickThrough(testStatus_);
        SetMenuFontScale(testStatus_, 0.24f);
        testMetrics_ = testStatus_;
        UpdateGestureTestDisplay();
    }

    void HandleGestureTestPrediction(int prediction, const std::array<float, 30>& features) {
        if (!testRunning_) return;
        const auto now = std::chrono::steady_clock::now();
        if (prediction < 0) {
            ++testFrameOutputGaps_;
        }
        if (testAwaitNeutral_) {
            if (prediction == 5) {
                if (testNeutralStart_ == std::chrono::steady_clock::time_point{}) testNeutralStart_ = now;
                if (now - testNeutralStart_ >= std::chrono::milliseconds(200)) {
                    testNeutralBaseline_ = features;
                    testNeutralBaselineValid_ = true;
                    testAwaitNeutral_ = false;
                    testCandidate_ = -2;
                    testPoseDepartedNeutral_ = false;
                    testGesturePeakAngleDelta_ = 0.0f;
                    testNeutralStart_ = {};
                    testAttemptStart_ = now;
                }
            } else {
                testNeutralStart_ = {};
            }
            return;
        }
        float maxAngleDelta = 0.0f;
        if (testNeutralBaselineValid_) {
            for (size_t i = 0; i < features.size(); ++i)
                if (i % 3 != 2) maxAngleDelta = std::max(maxAngleDelta,
                    std::abs(features[i] - testNeutralBaseline_[i]));
        }
        testGesturePeakAngleDelta_ = std::max(testGesturePeakAngleDelta_, maxAngleDelta);
        // LR is closed-set, so require visible joint-angle movement before its class flicker
        // can create an input event. Reach ratios are excluded from this movement threshold.
        const bool intentionalBend = testNeutralBaselineValid_ &&
            maxAngleDelta >= kGestureTestMinAngleDeltaDegrees;
        const bool returnedToNeutral = prediction == 5 && !intentionalBend;
        if (intentionalBend) testPoseDepartedNeutral_ = true;

        if (returnedToNeutral && testPoseDepartedNeutral_) {
            if (testCandidate_ != -2 && now - testCandidateStart_ >= std::chrono::milliseconds(150)) {
                RecordGestureTestAttempt(-1, true, now, testGesturePeakAngleDelta_);
            }
            testPoseDepartedNeutral_ = false;
            testCandidate_ = -2;
            testAwaitNeutral_ = true;
            testNeutralStart_ = now;
            return;
        }

        if (!intentionalBend) {
            testCandidate_ = -2;
            return;
        }
        const int gatePrediction = prediction == 5 ? -1 : prediction;
        if (gatePrediction == 5) {
            testCandidate_ = -2;
            return;
        }
        if (gatePrediction != testCandidate_) {
            testCandidate_ = gatePrediction;
            testCandidateStart_ = now;
            return;
        }
        if (now - testCandidateStart_ < std::chrono::milliseconds(150)) return;
        if (gatePrediction < 0) {
            RecordGestureTestAttempt(-1, true, now, testGesturePeakAngleDelta_);
            testAwaitNeutral_ = true;
            return;
        }
        RecordGestureTestAttempt(GestureDigit(gatePrediction), true, now, testGesturePeakAngleDelta_);
        testAwaitNeutral_ = true;
    }

    void RecordGestureTestAttempt(int predictedDigit, bool trackingValid,
                                 std::chrono::steady_clock::time_point now,
                                 float maxAngleDeltaDegrees) {
        if (!testRunning_ || static_cast<size_t>(testTargetIndex_) >= testSequence_.size()) return;
        const double delayMs = std::chrono::duration<double, std::milli>(now - testAttemptStart_).count();
        testResponseMs_.push_back(delayMs);
        const int target = testSequence_[testTargetIndex_];
        const bool correct = trackingValid && predictedDigit == target;
        ++testAttemptCount_;
        const int digitIndex = target;
        ++testDigitAttempts_[digitIndex];
        if (correct) {
            ++testHitCount_;
            ++testDigitHits_[digitIndex];
            ++testStreak_;
            testMaxStreak_ = std::max(testMaxStreak_, testStreak_);
        } else {
            testStreak_ = 0;
        }
        std::ostringstream row;
        const double elapsedSessionMs = std::chrono::duration<double, std::milli>(now - testSessionStart_).count();
        const size_t sequenceIndex = CurrentTestSequenceIndex();
        const size_t sequenceStart = sequenceIndex == 0 ? 0 : testSequenceEnds_[sequenceIndex - 1];
        const size_t sequencePosition = static_cast<size_t>(testTargetIndex_) - sequenceStart + 1;
        row << std::fixed << std::setprecision(3) << elapsedSessionMs << ','
            << (sequenceIndex + 1) << ',' << testSequenceNames_[sequenceIndex] << ','
            << (testTargetIndex_ + 1) << ',' << sequencePosition << ',' << testRandomSeed_ << ',' << target << ',';
        if (predictedDigit >= 0) row << predictedDigit;
        const double digitAccuracy = 100.0 * testDigitHits_[digitIndex] / testDigitAttempts_[digitIndex];
        row << ',' << (correct ? 1 : 0) << ',' << std::fixed << std::setprecision(3) << delayMs
            << ',' << std::setprecision(1) << maxAngleDeltaDegrees
            << ',' << (trackingValid ? 1 : 0) << ',' << testFrameOutputGaps_ << ',' << testInvalidTrackingFrames_
            << ',' << testDigitAttempts_[digitIndex] << ',' << testDigitHits_[digitIndex]
            << ',' << std::fixed << std::setprecision(1) << digitAccuracy;
        for (int model = 0; model < kDebugMethodCount; ++model)
            row << ',' << PredictionForCsv(model);
        testSession_.push_back(row.str());
        testFeedback_ = correct ? "CORRECT" : (!trackingValid || predictedDigit < 0 ? "NO OUTPUT" : "WRONG");
        testFeedbackUntil_ = now + std::chrono::milliseconds(500);
        for (int i = 0; i < kDebugMethodCount; ++i) {
            if (!debugBoxes_[i]) continue;
            if (!inferenceEnabled_[i]) {
                debugBoxes_[i]->SetSurfaceColor(0, ui_.BackgroundColor);
                continue;
            }
            const int modelDigit = GestureDigit(lastPredictions_[i]);
            const bool modelCorrect = modelDigit >= 0 && modelDigit == target;
            debugBoxes_[i]->SetSurfaceColor(0, modelCorrect ? OVR::Vector4f(0.0f, 0.65f, 0.12f, 1.0f) :
                                                             OVR::Vector4f(0.75f, 0.03f, 0.03f, 1.0f));
        }
        if (correct) {
            PlayTestFeedback(true);
            ++testTargetIndex_;
            if (static_cast<size_t>(testTargetIndex_) >= testSequence_.size()) {
                testCompletionPending_ = true;
            }
        } else {
            PlayTestFeedback(false);
        }
        UpdateGestureTestDisplay();
    }

    void UpdateGestureTestDisplay() {
        const size_t targetIndex = static_cast<size_t>(testTargetIndex_);
        const size_t sequenceIndex = CurrentTestSequenceIndex();
        const size_t sequenceStart = sequenceIndex == 0 ? 0 : testSequenceEnds_[sequenceIndex - 1];
        const size_t sequenceEnd = sequenceIndex < testSequenceEnds_.size()
            ? testSequenceEnds_[sequenceIndex] : testSequence_.size();
        const size_t sequenceLength = sequenceEnd - sequenceStart;
        const size_t localTarget = targetIndex > sequenceEnd ? sequenceLength : targetIndex - sequenceStart;
        const size_t visiblePosition = std::min(localTarget, sequenceLength ? sequenceLength - 1 : 0);
        const size_t windowStart = sequenceStart + (visiblePosition / testDigits_.size()) * testDigits_.size();
        for (int i = 0; i < 10; ++i) {
            if (!testDigits_[i]) continue;
            const size_t sequenceIndex = windowStart + i;
            if (sequenceIndex >= sequenceEnd) {
                testDigits_[i]->SetText("");
                testDigits_[i]->SetSurfaceColor(0, {0.08f, 0.08f, 0.10f, 1.0f});
            } else {
                testDigits_[i]->SetText(std::to_string(testSequence_[sequenceIndex]).c_str());
                if (sequenceIndex < sequenceStart + localTarget) testDigits_[i]->SetSurfaceColor(0, {0.0f, 0.65f, 0.12f, 1.0f});
                else if (sequenceIndex == sequenceStart + localTarget) testDigits_[i]->SetSurfaceColor(0, {1.0f, 0.80f, 0.0f, 1.0f});
                else testDigits_[i]->SetSurfaceColor(0, {0.08f, 0.08f, 0.10f, 1.0f});
            }
        }
        UpdateGestureTestMetrics();
    }

    size_t CurrentTestSequenceIndex() const {
        if (testSequenceEnds_.empty()) return 0;
        const auto it = std::upper_bound(testSequenceEnds_.begin(), testSequenceEnds_.end(),
                                         static_cast<size_t>(testTargetIndex_));
        return it == testSequenceEnds_.end() ? testSequenceEnds_.size() - 1
                                             : static_cast<size_t>(it - testSequenceEnds_.begin());
    }

    void AppendTestSequence(const std::string& name, const std::string& digits) {
        testSequenceNames_.push_back(name);
        for (char digit : digits) testSequence_.push_back(digit - '0');
        testSequenceEnds_.push_back(testSequence_.size());
    }

    void BuildGestureTestSequence() {
        testSequence_.clear();
        testSequenceEnds_.clear();
        testSequenceNames_.clear();
        testSequence_.reserve(73);
        AppendTestSequence("1234567890", "1234567890");
        AppendTestSequence("30624700", "30624700");
        AppendTestSequence("5678456782", "5678456782");
        AppendTestSequence("20001024", "20001024");
        AppendTestSequence("20261115", "20261115");
        AppendTestSequence("998244353", "998244353");
        testRandomSeed_ = static_cast<unsigned int>(std::time(nullptr));
        std::mt19937 random(testRandomSeed_);
        std::uniform_int_distribution<int> digit(0, 9);
        std::string randomDigits;
        randomDigits.reserve(20);
        for (int i = 0; i < 20; ++i) randomDigits.push_back(static_cast<char>('0' + digit(random)));
        AppendTestSequence("random20", randomDigits);
    }

    void UpdateGestureTestMetrics() {
        if (!testMetrics_ || testMetrics_ != testStatus_) return;
        std::ostringstream out;
        const double accuracy = testAttemptCount_ ? 100.0 * testHitCount_ / testAttemptCount_ : 0.0;
        out << std::fixed << std::setprecision(0) << "Acc " << accuracy << "%  ";
        if (testResponseMs_.empty()) out << "Avg input --  ";
        else {
            double totalMs = 0.0;
            for (double responseMs : testResponseMs_) totalMs += responseMs;
            out << std::setprecision(1) << "Avg input " << (totalMs / testResponseMs_.size() / 1000.0) << "s  ";
        }
        out << "Hit " << testHitCount_ << "  Streak " << testStreak_;
        const std::string value = out.str();
        if (value != testMetricText_) {
            testMetrics_->SetText(value.c_str());
            testMetricText_ = value;
        }
    }

    void UpdateGestureTestUi() {
        if (testRunning_ && testFeedbackUntil_ != std::chrono::steady_clock::time_point{} &&
            std::chrono::steady_clock::now() >= testFeedbackUntil_) {
            if (testCompletionPending_) {
                testCompletionPending_ = false;
                FinishGestureTest("COMPLETE");
                return;
            }
            testFeedback_.clear();
            testFeedbackUntil_ = {};
            if (testPanel_) testPanel_->SetSurfaceColor(0, {0.02f, 0.02f, 0.05f, 0.92f});
            for (auto* box : debugBoxes_) if (box) box->SetSurfaceColor(0, ui_.BackgroundColor);
        }
        if (testRunning_ && testStatus_) {
            std::ostringstream status;
            if (!testFeedback_.empty()) status << testFeedback_ << "  ";
            const size_t sequenceIndex = CurrentTestSequenceIndex();
            const size_t sequenceStart = sequenceIndex == 0 ? 0 : testSequenceEnds_[sequenceIndex - 1];
            const size_t sequenceEnd = testSequenceEnds_[sequenceIndex];
            const size_t sequencePosition = std::min(static_cast<size_t>(testTargetIndex_) - sequenceStart + 1,
                                                     sequenceEnd - sequenceStart);
            status << "RUNNING SEQ " << (sequenceIndex + 1) << "/" << testSequenceEnds_.size()
                   << " · " << sequencePosition << "/" << (sequenceEnd - sequenceStart)
                   << " · " << std::min(testTargetIndex_ + 1, static_cast<int>(testSequence_.size()))
                   << "/" << testSequence_.size();
            testStatusText_ = status.str();
            if (testPanel_) {
                if (testFeedback_ == "CORRECT") testPanel_->SetSurfaceColor(0, {0.0f, 0.45f, 0.08f, 0.98f});
                else if (testFeedback_ == "WRONG" || testFeedback_ == "NO OUTPUT")
                    testPanel_->SetSurfaceColor(0, {0.65f, 0.02f, 0.02f, 0.98f});
            }
            UpdateGestureTestMetrics();
            testStatus_->SetSurfaceColor(0, testFeedback_ == "CORRECT" ? OVR::Vector4f(0.0f, 0.65f, 0.12f, 1.0f) :
                testFeedback_ == "WRONG" || testFeedback_ == "NO OUTPUT" ? OVR::Vector4f(0.8f, 0.05f, 0.05f, 1.0f) : OVR::Vector4f(0.02f, 0.02f, 0.05f, 0.92f));
        }
        UpdateGestureTestMetrics();
    }

    void FinishGestureTest(const char* result) {
        if (!testRunning_) return;
        testRunning_ = false;
        testAwaitNeutral_ = false;
        const std::string path = recordingDirectory_ + "/gesture_test_" +
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()) + ".csv";
        std::ofstream csv(path);
        if (csv) {
            csv << "session_elapsed_ms,sequence_index,sequence_name,sequence_position,sequence_digit_position,sequence_seed,target_digit,predicted_digit,correct,response_ms,max_angle_delta_deg,tracking_valid,valid_frame_output_gaps,invalid_tracking_frames,target_attempts,target_hits,target_accuracy_pct,strict_prediction,companion_prediction,naive_prediction,lr_prediction,svm_prediction,random_forest_prediction,knn_prediction\n";
            for (const auto& row : testSession_) csv << row << '\n';
            csv.close();
            __android_log_print(ANDROID_LOG_INFO, "GestureTest", "Saved %s (%s)", path.c_str(), result);
        } else {
            __android_log_print(ANDROID_LOG_ERROR, "GestureTest", "Could not save %s", path.c_str());
        }
        testStatusText_ = csv ? (std::string(result) + " CSV saved") : "ERROR - CSV save failed";
        if (testPanel_) testPanel_->SetSurfaceColor(0, {0.02f, 0.02f, 0.05f, 0.92f});
        for (auto* box : debugBoxes_) if (box) box->SetSurfaceColor(0, ui_.BackgroundColor);
        testFeedbackUntil_ = {};
        if (testStatus_) testStatus_->SetSurfaceColor(0, csv ? OVR::Vector4f(0.02f, 0.02f, 0.05f, 0.92f) : OVR::Vector4f(0.8f, 0.05f, 0.05f, 1.0f));
        UpdateGestureTestDisplay();
    }

    void PlayTestFeedback(bool correct) {
        if (!javaVm_ || !modelActivity_) return;
        JNIEnv* env = nullptr;
        bool attached = false;
        if (javaVm_->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (javaVm_->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
            attached = true;
        }
        jclass cls = env->GetObjectClass(modelActivity_);
        jmethodID method = env->GetMethodID(cls, "playGestureFeedback", "(Z)V");
        if (method) env->CallVoidMethod(modelActivity_, method, correct ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        if (attached) javaVm_->DetachCurrentThread();
    }

    void UpdateDebugUiPoses(const OVR::Posef& headPose) {
        for (int i = 0; i < kDebugMethodCount; ++i) {
            const int row = i / 2;
            const int column = i % 2;
            if (debugBoxes_[i]) {
                const OVR::Vector3f offset(0.34f + column * 0.44f, 0.67f - row * 0.21f, -1.2f);
                ui_.SetWorldPose(debugBoxes_[i], headPose * OVR::Posef(OVR::Quatf(), offset));
            }
        }
        if (!testAnchored_) {
            testPanelPose_ = OVR::Posef(OVR::Quatf(), {0.0f, -0.40f, -1.2f});
            testAnchored_ = true;
        }
        const auto placeTest = [this](OVRFW::VRMenuObject* object, const OVR::Vector3f& offset) {
            if (object) ui_.SetWorldPose(object, testPanelPose_ * OVR::Posef(OVR::Quatf(), offset));
        };
        placeTest(testPanel_, {0.0f, -0.10f, -0.015f});
        for (int i = 0; i < 10; ++i) placeTest(testDigits_[i], {-0.675f + 0.15f * i, 0.21f, 0.0f});
        placeTest(testStartButton_, {-0.30f, -0.02f, 0.0f});
        placeTest(testStopButton_, {0.30f, -0.02f, 0.0f});
        placeTest(testStatus_, {0.0f, -0.28f, 0.0f});
    }

    void AnchorSettingsPanel(const OVR::Posef& initialHeadPose) {
        const float halfYaw = -0.523598776f;
        const OVR::Quatf inwardYaw(0.0f, std::sin(halfYaw), 0.0f, std::cos(halfYaw));
        settingsPanelPose_ = initialHeadPose * OVR::Posef(inwardYaw, {1.2990381f, 0.40f, -0.75f});
        const auto place = [this](OVRFW::VRMenuObject* object, const OVR::Vector3f& localOffset) {
            if (object) ui_.SetWorldPose(object, settingsPanelPose_ * OVR::Posef(OVR::Quatf(), localOffset));
        };
        place(settingsBackground_, {0.0f, 0.0f, -0.015f});
        if (settingsBackground_) settingsBackground_->SetSurfaceColor(0, {0.0f, 0.0f, 0.1f, 0.0f});
        place(settingsTitle_, {0.0f, 0.36f, 0.0f});
        for (int i = 0; i < kDebugMethodCount; ++i) {
            const int row = i / 2;
            const int column = i % 2;
            place(algorithmToggles_[i], {-0.23f + column * 0.47f, -row * 0.17f, 0.0f});
        }
    }

    HandRecorder recorder_;
    JavaVM* javaVm_ = nullptr;
    jobject modelActivity_ = nullptr;
    jmethodID predictModelMethod_ = nullptr;
    jmethodID loadModelMethod_ = nullptr;
    bool modelReady_ = false;
    bool trackingInvalid_ = false;
    bool hasLastInferenceFrame_ = false;
    std::chrono::steady_clock::time_point lastInferenceFrame_{};
    std::array<int, 7> lastPredictions_{{-2, -2, -2, -2, -2, -2, -2}};
    std::array<int, 7> inferenceCounts_{};
    std::array<double, 7> inferenceTotalMs_{};
    std::array<std::vector<double>, 7> inferenceSamples_{};
    std::array<uint64_t, 7> lossFrames_{};
    HeadsetAlgorithms::RuleState strictRuleState_{};
    HeadsetAlgorithms::RuleState companionRuleState_{};
    std::string recordingDirectory_;
    OVRFW::VRMenuObject* statusLabel_ = nullptr;
    OVRFW::VRMenuObject* settingsBackground_ = nullptr;
    OVRFW::VRMenuObject* settingsTitle_ = nullptr;
    OVR::Posef settingsPanelPose_;
    std::array<OVRFW::VRMenuObject*, 7> debugBoxes_{};
    std::vector<int> testSequence_;
    std::vector<size_t> testSequenceEnds_;
    std::vector<std::string> testSequenceNames_;
    unsigned int testRandomSeed_ = 0;
    std::array<OVRFW::VRMenuObject*, 10> testDigits_{};
    OVRFW::VRMenuObject* testPanel_ = nullptr;
    OVRFW::VRMenuObject* testStartButton_ = nullptr;
    OVRFW::VRMenuObject* testStopButton_ = nullptr;
    OVRFW::VRMenuObject* testStatus_ = nullptr;
    OVRFW::VRMenuObject* testMetrics_ = nullptr;
    OVR::Posef testPanelPose_;
    bool testAnchored_ = false;
    bool testRunning_ = false;
    bool testAwaitNeutral_ = false;
    bool testCompletionPending_ = false;
    int testTargetIndex_ = 0;
    int testCandidate_ = -2;
    int testAttemptCount_ = 0;
    int testHitCount_ = 0;
    int testStreak_ = 0;
    int testMaxStreak_ = 0;
    uint64_t testFrameOutputGaps_ = 0;
    uint64_t testInvalidTrackingFrames_ = 0;
    std::string testFeedback_;
    std::string testStatusText_ = "READY";
    std::string testMetricText_;
    std::vector<std::string> testSession_;
    std::vector<double> testResponseMs_;
    std::array<int, 10> testDigitAttempts_{};
    std::array<int, 10> testDigitHits_{};
    std::array<float, 30> testNeutralBaseline_{};
    float testGesturePeakAngleDelta_ = 0.0f;
    bool testNeutralBaselineValid_ = false;
    bool testPoseDepartedNeutral_ = false;
    std::chrono::steady_clock::time_point testCandidateStart_{};
    std::chrono::steady_clock::time_point testNeutralStart_{};
    std::chrono::steady_clock::time_point testAttemptStart_{};
    std::chrono::steady_clock::time_point testFeedbackUntil_{};
    std::chrono::steady_clock::time_point testSessionStart_{};
    std::array<OVRFW::VRMenuObject*, 7> algorithmToggles_{};
    std::array<std::string, 7> debugBoxText_{};
    std::array<bool, 7> inferenceEnabled_{{true, true, true, true, true, true, true}};
    bool settingsAnchored_ = false;
    OVRFW::ControllerRenderer controllerRenderL_;
    OVRFW::ControllerRenderer controllerRenderR_;
    OVRFW::HandRenderer handRendererL_;
    OVRFW::HandRenderer handRendererR_;
    OVRFW::TinyUI ui_;
    OVRFW::SimpleBeamRenderer beamRenderer_;
    std::vector<OVRFW::ovrBeamRenderer::handle_t> beams_;
    OVRFW::ovrAxisRenderer axisRendererL_;
    OVRFW::ovrAxisRenderer axisRendererR_;
    bool handTrackedL_ = false;
    bool handTrackedR_ = false;


    OVR::Vector4f jointColor_{0.4, 0.5, 0.2, 0.5};
    OVR::Vector4f capsuleColor_{0.4, 0.2, 0.2, 0.5};

    bool renderMeshL_ = true;
    bool renderMeshR_ = true;
    bool renderJointsL_ = true;
    bool renderJointsR_ = true;
    bool renderCapsulesL_ = false;
    bool renderCapsulesR_ = false;


    std::vector<OVRFW::GeometryRenderer> handJointRenderersL_;
    std::vector<OVRFW::GeometryRenderer> handJointRenderersR_;
    std::vector<OVRFW::GeometryRenderer> handCapsuleRenderersL_;
    std::vector<OVRFW::GeometryRenderer> handCapsuleRenderersR_;
};

ENTRY_POINT(XrHandsApp)
