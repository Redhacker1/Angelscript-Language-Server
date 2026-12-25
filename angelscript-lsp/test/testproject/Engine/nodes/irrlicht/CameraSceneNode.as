

namespace irrlicht::Nodes
{
    shared class CameraSceneNode : BaseCameraSceneNode
    {
        private float PI = 3.14159;
        private float RADTODEG = 360 / (PI * 2);
        private float DEGTORAD = PI / 180.0;

        CameraSceneNode(ISceneNode@ parent, int ID = -1, vector3df position = vector3df(), vector3df targetDirection = vector3df(0, 0, 100))
        {
            setID(ID);
            setPosition(position);
            setTarget(targetDirection);
            setUpVector(vector3df(0, 1, 0));
            setParent(parent);

            this.NearValue = 1.0f; // Set default near value
            this.FarValue = 3000.0f; // Set default far value

            this.FOV = PI / 2.5;

            auto size = GetVideoDriver().getCurrentRenderTargetSize();

            if(size.Width != 0 && size.Height != 0)
            {
                this.AspectRatio = float(size.Width) / float(size.Height);
            }
            else
            {
                this.AspectRatio = 4.f / 3.f; // Default aspect ratio if size is zero
            }

            // Initialize forward vector from lookat
            vector3df dir = targetDirection - position;
            if (abs(dir.getLengthSQ()) >= .01f)
                dir.normalize();
            else
                dir = vector3df(0,0,1);
            setForward(dir);

            vector3df pos = SceneNode::getAbsolutePosition();
            ViewMatrix.buildCameraLookAtMatrixLH(pos, pos + getForward(), getUpVector());
            recalculateProjectionMatrix();
        }

        void onFrame(uint timeMs)
        {
            //print("FreeLook called");
            //FreeLook();
            FreeMove(timeMs / 1000.0f); // Convert timeMs to seconds for deltaTime
        }


        float moveSpeed = 1.0f; // Default move speed
        vector3df velocity = vector3df(0.0f, 0.0f, 0.0f); // Default velocity
        void FreeMove(float deltaTime)
        {
            vector3df forward = getForward();
            vector3df right = forward.crossProduct(getUpVector());
            right.normalize();

            if(InputHandler::KeyboardKeyDown(KeyCode::KeyW))
                velocity += forward * moveSpeed * deltaTime;
            if(InputHandler::KeyboardKeyDown(KeyCode::KeyS))
                velocity -= forward * moveSpeed * deltaTime;
            if(InputHandler::KeyboardKeyDown(KeyCode::KeyA))
                velocity += right * moveSpeed * deltaTime;
            if(InputHandler::KeyboardKeyDown(KeyCode::KeyD))
                velocity -= right * moveSpeed * deltaTime;

            vector3df newPosition = getPosition() + velocity;
            setPosition(newPosition);
            velocity = vector3df(0.0f, 0.0f, 0.0f); // Reset velocity after movement
        }

        float yaw = 0;
        float pitch = 0;

        void FreeLook()
        {
            const vector2di mouseDelta = InputHandler::MouseDelta();

            if (mouseDelta.X == 0 && mouseDelta.Y == 0)
                return;

            float MouseSensitivity = 0.06f;

            yaw   += mouseDelta.X * MouseSensitivity;
            pitch -= mouseDelta.Y * MouseSensitivity;

            pitch = clamp(pitch, -89.0f, 89.0f);

            const float radYaw   = yaw   * DEGTORAD;
            const float radPitch = pitch * DEGTORAD;

            const float cosPitch = cos(radPitch);

            vector3df forward(
                cos(radYaw) * cosPitch,
                sin(radPitch),
                sin(radYaw) * cosPitch
            );

            setForward(forward);
        }

        void onRegisterSceneNode()
        {
            SceneManager@ smgr = GetSceneManager();
            if (smgr !is null)
            {
                // Recompute view matrix from current transform
                vector3df pos = SceneNode::getAbsolutePosition();
                ViewMatrix.buildCameraLookAtMatrixLH(pos, pos + Forward, UpVector);

                smgr.registerNodeForRendering(this, ESceneNodeRenderPass::Camera);
            }
        }

        void render()
        {
            VideoDriver@ driver = GetVideoDriver();
            if (driver !is null)
            {
                recalculateProjectionMatrix();
                driver.setTransform(ETransformationState::Projection, ProjectionMatrix);
                driver.setTransform(ETransformationState::View, ViewMatrix);
            }
        }

        void recalculateProjectionMatrix()
        {
            ProjectionMatrix.buildProjectionMatrixPerspectiveFovLH(FOV, AspectRatio, NearValue, FarValue);
            recalculateViewArea();
        }

        void recalculateViewArea()
        {
            matrix4 vp = ProjectionMatrix * ViewMatrix;
            ViewArea.setFrom(vp);
            ViewArea.cameraPosition = SceneNode::getAbsolutePosition();
        }
    }
}