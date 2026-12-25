    shared abstract class BaseCameraSceneNode : SceneNode, ICamera
    {
        BaseCameraSceneNode()
        {
            @BackingCamera = internal_CreateCameraProxy(this);
        }

        ~BaseCameraSceneNode()
        {

        }

        void setProjectionMatrix(const matrix4&in projection, bool isOrthogonal = false) 
        {
            ProjectionMatrix = projection;
            IsOrthogonal = isOrthogonal;
        }
        matrix4 getProjectionMatrix() const 
        {
            return ProjectionMatrix;
        } 

        void setViewMatrix(const matrix4&in view) 
        {
            ViewMatrix = view;
        }
        matrix4 getViewMatrix() const 
        {
            return ViewMatrix;
        }

        void setForward(const vector3df&in dir) { Forward = dir; }
        vector3df getForward() const { return Forward; }

        void setTarget(const vector3df&in pos) { Target = pos; }
        vector3df getTarget() const { return Target; }

        void setRotation(const vector3df&in rotation) { CameraRotation = rotation; }
        vector3df getRotation() const { return CameraRotation; }

        void setUpVector(const vector3df&in pos) { UpVector = pos; }
        vector3df getUpVector() const { return UpVector; }

        void setNearValue(float nearValue) { NearValue = nearValue; }
        float getNearValue() const { return NearValue; }

        void setFarValue(float farValue) { FarValue = farValue; }
        float getFarValue() const { return FarValue; }

        void setAspectRatio(float aspectRatio) { AspectRatio = aspectRatio; }
        float getAspectRatio() const { return AspectRatio; }

        void setFOV(float fov) { FOV = fov; }
        float getFOV() const { return FOV; }

        SViewFrustum getViewFrustum(bool) const
        {
            return ViewArea;
        }

        bool isOrthogonal() const { return IsOrthogonal; }

        ISceneNode@ getAssociatedSceneNode() { return this; }        
        const ISceneNode@ getAssociatedSceneNode() const { return this; }

        void bindTargetAndRotation(bool bound) { TargetAndRotationBound = bound; }
        bool isTargetAndRotationBound() const { return TargetAndRotationBound; }

        vector3df getAbsolutePosition() const { return SceneNode::getAbsolutePosition(); }

        Camera@ opCast() { return BackingCamera; }
        Camera@ opImplCast() { return BackingCamera; }

        const Camera@ opCast() const { return BackingCamera; }
        const Camera@ opImplCast() const { return BackingCamera; }


        // Internal Data members.
        private Camera@ BackingCamera;
        matrix4 ProjectionMatrix;
        matrix4 ViewMatrix;

        vector3df Forward;
        vector3df Target;
        vector3df CameraRotation;
        vector3df UpVector;

        float NearValue;
        float FarValue;
        float AspectRatio;
        float FOV;

        bool TargetAndRotationBound;
        bool IsOrthogonal;

        SViewFrustum ViewArea;

    }